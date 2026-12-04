/** Typed client for the proxy's admin API.
 *
 *  The shapes here mirror core/src/lr_json.cpp one-for-one; when a field is
 *  added there, it shows up here as a compile error rather than as a silent
 *  `undefined` in a table cell. */
import { normalizeConfig } from '@/lib/normalize'


export type LogLevel = 'info' | 'warn' | 'error'
export type LogKind = 'chat' | 'embeddings' | 'responses' | 'anthropic' | 'gemini' | 'gemini_stream' | 'audio' | 'images' | 'models' | 'admin' | 'system'
export type HealthState = 'unknown' | 'healthy' | 'degraded' | 'open'
export type Protocol =
  | 'openai'
  | 'anthropic'
  | 'gemini'
  | 'openai_responses'
  /** Azure OpenAI: OpenAI's JSON behind a deployment path, an `api-key` header
   *  and a mandatory `api-version` query. */
  | 'azure'
  /** Vertex AI: Gemini's generateContent JSON, OAuth2 bearer, project/location path. */
  | 'vertex'
  /** AWS Bedrock's Converse API: its own body, SigV4-signed, region required. */
  | 'bedrock'
  /** Ollama's /api/chat: its own body and newline-delimited JSON stream. */
  | 'ollama'
  | `plugin:${string}`

export interface LogEntry {
  seq: number
  time_unix: number
  time: string
  date: string
  datetime: string
  level: LogLevel
  request_id: string
  kind: LogKind
  /** The ingress request line. `path` is what the client called, before any
   *  protocol conversion, so a Gemini call and its OpenAI equivalent differ
   *  here. */
  method: string
  path: string
  ingress_protocol: string
  client_ip: string
  user_agent: string
  model: string
  provider: string
  upstream_model: string
  upstream_protocol: string
  status: number
  stream: boolean
  failover: boolean
  attempt: number
  attempts_total: number
  latency_ms: number
  /** Where that latency went: waiting for an earlier candidate, the relay's time
   *  to its first byte, and the streaming phase (0 when it arrived at once). */
  wait_ms: number
  ttfb_ms: number
  stream_ms: number
  /** Bytes literouter sent upstream. `bytes` below is the response size. */
  request_bytes: number
  bytes: number
  /** Usage the selected relay reported. Zero is real for media endpoints. */
  prompt_tokens: number
  completion_tokens: number
  cost_usd: number
  /** Local response-cache decision: "hit", "miss", or empty. */
  cache_status: string
  message: string
  /** Redacted and size-limited by the server; omitted when body logging is off. */
  request_body?: string
  response_body?: string
}

export interface ProviderStat {
  provider: string
  requests: number
  successes: number
  failures: number
  aborted: number
  retries_in: number
  bytes_out: number
  bytes_in: number
  tokens_prompt: number
  tokens_completion: number
  latency_ms_last: number
  latency_ms_avg: number
  latency_ms_p95: number
  cost_usd: number
  last_used_unix: number
}

export interface ModelStat {
  model: string
  requests: number
  successes: number
  failures: number
  tokens_prompt: number
  tokens_completion: number
  cost_usd: number
  latency_ms_avg: number
  last_used_unix: number
}

export interface ProviderHealth {
  provider: string
  state: HealthState
  consecutive_failures: number
  total_failures: number
  last_error: string
  cooldown_remaining: number
}

/** One bucket of traffic, for the trend chart. */
export interface TrafficBucket {
  hour_unix: number
  /** How wide this bucket is. Carried per bucket because
   *  `server.traffic_bucket_sec` can change between runs, and a reader that
   *  assumed 3600 would mislabel a restored history. */
  bucket_sec: number
  requests: number
  successes: number
  failures: number
  bytes_out: number
  tokens_prompt: number
  tokens_completion: number
  cost_usd: number
}

export interface Snapshot {
  running: boolean
  host: string
  port: number
  base_url: string
  started_unix: number
  uptime_sec: number
  config_path: string
  /** Whether the server can write its config file back. False on a read-only
   *  deployment (e.g. a systemd unit that mounts the config directory read-only),
   *  where a save can never land. */
  config_writable: boolean
  version: string
  total_requests: number
  total_success: number
  total_failure: number
  active_requests: number
  bytes_out: number
  tokens_prompt: number
  tokens_completion: number
  latency_ms_avg: number
  cost_usd: number
  log_seq: number
  breakers_open: number
  /** The most recent buckets, oldest first; empty until there has been traffic. */
  hourly: TrafficBucket[]
  /** The bucket width the trend above was recorded at, and how many buckets the
   *  server keeps. Both travel with the snapshot so a chart cannot mislabel a
   *  minute-resolution history as hourly. */
  traffic_bucket_sec: number
  traffic_bucket_count: number
  /** Whether the local response cache is storing answers. */
  cache_enabled: boolean
  cache_hits: UInt64
  cache_misses: UInt64
  cache_entries: UInt64
  providers: ProviderStat[]
  model_stats: ModelStat[]
  health: ProviderHealth[]
}

/** True when the server holds a config file it cannot write, so the console's
 *  Save can never land and should explain why instead of failing on click. A
 *  server with no config file at all is not read-only: it applies the draft in
 *  memory. */
export function isConfigReadOnly(snapshot: Snapshot | null | undefined): boolean {
  return Boolean(snapshot?.config_path) && snapshot?.config_writable === false
}

export interface ProviderProbe {
  reachable: boolean
  status: number
  latency_ms: number
  detail: string
  models: string[]
}

export interface ModelInfo {
  id: string
  object: string
  owned_by?: string
  literouter?: { enabled?: boolean; kind?: string; policy?: string; targets?: string[] }
}

/** A provider's secret as it is held in the config file: a literal, a ${VAR}
 *  reference, or empty. The console only ever sees the reference; a literal is
 *  blanked by the server and marked, and an untouched blank means "keep". */
export interface ModelPricing {
  price_in_per_million: number
  price_out_per_million: number
}

export interface ProviderConfig {
  id: string
  name: string
  base_url: string
  api_key: string
  api_key_source?: 'literal' | 'env'
  api_key_clear?: boolean
  enabled: boolean
  priority: number
  weight: number
  timeout_sec: number
  connect_timeout_sec: number
  supports_stream: boolean
  models: string[]
  groups: string[]
  headers: Record<string, string>
  /** API-only markers for redacted authentication headers. */
  headers_source: Record<string, 'literal' | 'env'>
  headers_clear: string[]
  chat_path: string
  embeddings_path: string
  protocol: Protocol
  /** Azure: the api-version query value. Vertex: the API version segment. */
  api_version: string
  /** Bedrock: the AWS region. Vertex: the location. */
  region: string
  /** Vertex: the project id. */
  project: string
  /** Vertex: path to a service-account JSON key. */
  credentials_file: string
  /** Bedrock SigV4 credentials; `${VAR}` references are resolved at signing time. */
  aws_access_key: string
  aws_access_key_source?: 'literal' | 'env'
  aws_access_key_clear?: boolean
  aws_secret_key: string
  aws_secret_key_source?: 'literal' | 'env'
  aws_secret_key_clear?: boolean
  aws_session_token: string
  aws_session_token_source?: 'literal' | 'env'
  aws_session_token_clear?: boolean
  /** Drop the Responses API's server-side state (item ids, `encrypted*` fields,
   *  `previous_response_id`) before forwarding. Only a relay whose protocol is
   *  `openai_responses` carries that state. */
  strip_responses_state: boolean
  /** Relay-side in-flight limit; 0 is unlimited. Relay-side, not a request constraint. */
  max_concurrent: number
  /** Relay-side rolling-minute start limit; 0 is unlimited. */
  requests_per_minute: number
  /** Dollars per million tokens. 0 means "not written down". */
  price_in_per_million: number
  price_out_per_million: number
  model_prices: Record<string, ModelPricing>
  note: string
}

export interface RouteTarget {
  provider?: string
  group?: string
  route?: string
  model?: string
  policy?: string
}

export interface RouteConfig {
  model: string
  targets: RouteTarget[]
  enabled: boolean
  policy: string
}

export interface ServerConfig extends SecretConfig {
  host: string
  port: number
  /** Both empty keep HTTP; TLS files and address changes require restart. */
  tls_cert_file: string
  tls_key_file: string
  api_key: string
  pass_through_unknown: boolean
  max_attempts: number
  /** "priority" | "fastest" | "cheapest" | "round_robin" — how the candidate chain is ordered. */
  routing_policy: string
  /** Whole-request budget in seconds; 0 disables it. */
  request_deadline_sec: number
  /** Seconds a conversation stays pinned to the relay that answered it; 0 off. */
  session_affinity_sec: number
  /** Apply the config file when it changes on disk. */
  reload_on_change: boolean
  circuit_failure_threshold: number
  circuit_cooldown_sec: number
  skip_open_circuits: boolean
  log_capacity: number
  log_bodies: boolean
  log_body_limit: number
  persist_telemetry: boolean
  web_ui: boolean
  /** Width of one traffic-trend bucket in seconds (below 60 is raised to 60). */
  traffic_bucket_sec: number
  /** How many buckets the trend keeps. */
  traffic_bucket_count: number
  /** Local response cache TTL in seconds; 0 disables it. */
  response_cache_ttl_sec: number
  /** Entries kept before the least recently used is evicted. */
  response_cache_max_entries: number
  /** OpenTelemetry OTLP/HTTP metrics endpoint; empty disables export. */
  otlp_endpoint: string
}

export type UInt64 = number | string

export interface SecretConfig {
  api_key: string
  api_key_source?: 'literal' | 'env'
  api_key_clear?: boolean
}

export interface AppConfig {
  schema?: number
  server: ServerConfig
  providers: ProviderConfig[]
  routes: RouteConfig[]
}

export type IssueLevel = 'error' | 'warning' | 'info'

export interface ValidationIssue {
  level: IssueLevel
  path: string
  message: string
}

export interface ValidationReport {
  ok: boolean
  summary: string
  issues: ValidationIssue[]
}

export interface ConfigResponse {
  path: string
  exists: boolean
  config: AppConfig
  validation: ValidationReport
  plugin_protocols?: `plugin:${string}`[]
  plugin_strategies?: string[]
  plugin_providers?: PluginProviderPreset[]
  plugin_panels?: PluginPanel[]
}

export type PluginLabel = string | { en: string; zh?: string }
export interface PluginField {
  key: string
  type: 'text' | 'number' | 'boolean' | 'string-map'
  label: PluginLabel
}
export interface PluginUi {
  title: PluginLabel
  page?: boolean
  fields?: PluginField[]
  actions?: PluginAction[]
}
export interface PluginAction {
  key: string
  label: PluginLabel
  path: string
  method: 'GET' | 'POST'
  results?: { key: string; label: PluginLabel }[]
}
export interface PluginPanel {
  id: string
  slot: 'providers' | 'routes' | 'settings'
  title: PluginLabel
}

export interface PluginProviderPreset {
  key: string
  id: string
  name: string
  base_url: string
  protocol: `plugin:${string}`
  models: string[]
  supports_stream: boolean
}

export interface PluginList {
  supported: boolean
  plugins: PluginInfo[]
}

export interface PluginInfo {
  id: string
  enabled: boolean
  provider: boolean
  error: string
  failures: UInt64
  options: Record<string, unknown>
  strategies: string[]
  providers?: PluginProviderPreset[]
  login?: 'codex' | 'oauth2_pkce'
  login_status?: 'signed_out' | 'pending' | 'connected' | 'refresh_due' | 'reauthorize' | 'busy'
  login_endpoints?: { authorize: string; token: string; upstream: string }
  ui?: PluginUi
}

export type PluginLoginStatus = 'pending' | 'connected' | 'failed' | 'cancelled' | 'expired'

export interface PluginUpload {
  id?: string
  folder?: string
  files: { path: string; source: string }[]
}

export interface PluginMarketEntry {
  id: string
  kind: 'middleware' | 'provider'
  version: string
  source: 'magpie-community' | 'literouter'
  url: string
}

export interface SaveResponse extends ValidationReport {
  saved: boolean
  path: string
}

export class ApiError extends Error {
  status: number
  data: unknown
  constructor(message: string, status: number, data: unknown) {
    super(message)
    this.name = 'ApiError'
    this.status = status
    this.data = data
  }
}

const KEY_STORAGE = 'lr.key'

let apiKey = ''
try { apiKey = localStorage.getItem(KEY_STORAGE) ?? '' } catch { /* Storage can be disabled. */ }

export const getApiKey = () => apiKey

export function setApiKey(key: string) {
  apiKey = key.trim()
  try {
    if (apiKey) localStorage.setItem(KEY_STORAGE, apiKey)
    else localStorage.removeItem(KEY_STORAGE)
  } catch { /* Keep the entered key usable for this page even without storage. */ }
}

function errorMessage(body: unknown, fallback: string): string {
  if (body && typeof body === 'object') {
    const error = (body as { error?: { message?: string } }).error
    if (error?.message) return error.message
    const summary = (body as { summary?: string }).summary
    if (summary) return summary
  }
  return fallback
}

async function request<T>(path: string, init: RequestInit = {}): Promise<T> {
  const requestKey = apiKey
  const headers: Record<string, string> = { Accept: 'application/json' }
  if (requestKey) headers['x-api-key'] = requestKey
  if (init.body) headers['Content-Type'] = 'application/json'

  const { response, text } = await (async () => {
    try {
      const response = await fetch(path, { ...init, headers, signal: init.signal ?? AbortSignal.timeout(30_000) })
      return { response, text: await response.text() }
    } catch (error) {
      if (requestKey !== apiKey) throw new DOMException('Credentials changed', 'AbortError')
      throw error
    }
  })()
  // A response authorized with the old key must not reopen the login dialog or
  // replace data after the operator has supplied a different credential.
  if (requestKey !== apiKey) throw new DOMException('Credentials changed', 'AbortError')
  let data: unknown = null
  if (text) {
    try {
      data = JSON.parse(text)
    } catch {
      data = text
    }
  }
  if (!response.ok) {
    throw new ApiError(errorMessage(data, response.statusText), response.status, data)
  }
  return data as T
}

export const api = {
  plugins: () => request<PluginList>('/__literouter/plugins'),
  startPluginLogin: (provider: string) => request<{ id: string; url: string; redirect_uri?: string; status: 'pending' }>('/__literouter/plugins/login/start', {
    method: 'POST', body: JSON.stringify({ provider }),
  }),
  completePluginLogin: (id: string, callback: string) => request<{ status: PluginLoginStatus }>('/__literouter/plugins/login/complete', {
    method: 'POST', body: JSON.stringify({ id, callback }),
  }),
  cancelPluginLogin: (id: string) => request<{ status: PluginLoginStatus }>('/__literouter/plugins/login/cancel', {
    method: 'POST', body: JSON.stringify({ id }),
  }),
  runPluginAction: (id: string, action: string) => request<{ values: Record<string, number | boolean> }>('/__literouter/plugins/action', {
    method: 'POST', body: JSON.stringify({ id, action }),
  }),
  pluginMarket: () => request<{ entries: PluginMarketEntry[] }>('/__literouter/plugins/market'),
  installMarketPlugin: (id: string) => request<PluginList & { installed: string }>('/__literouter/plugins/market/install', {
    method: 'POST', body: JSON.stringify({ id }),
  }),
  installPlugin: (upload: PluginUpload) => request<PluginList & { installed: string }>('/__literouter/plugins/install', {
    method: 'POST', body: JSON.stringify(upload),
  }),
  reloadPlugins: () => request<PluginList>('/__literouter/plugins/reload', { method: 'POST' }),
  removePlugin: (id: string) => request<PluginList & { cleanup_pending: boolean }>('/__literouter/plugins/remove', {
    method: 'POST', body: JSON.stringify({ id }),
  }),
  setPlugin: (id: string, change: { enabled: boolean } | { options: Record<string, unknown> }) =>
    request<PluginList>('/__literouter/plugins', { method: 'POST', body: JSON.stringify({ id, ...change }) }),
  status: () => request<Snapshot>('/__literouter/status'),
  logs: (since: number, limit = 500) =>
    request<{ entries: LogEntry[]; seq: number }>(
      `/__literouter/logs?since=${since}&limit=${limit}`,
    ),
  config: async (): Promise<ConfigResponse> => {
    const body = await request<ConfigResponse>('/__literouter/config')
    return { ...body, config: normalizeConfig(body.config) }
  },
  saveConfig: (config: AppConfig) =>
    request<SaveResponse>('/__literouter/config', {
      method: 'PUT',
      body: '{"config":' + JSON.stringify(config, null, 2) + '}',
    }),
  reload: () => request<ValidationReport>('/__literouter/reload', { method: 'POST' }),
  resetStats: () => request<{ ok: boolean }>('/__literouter/reset-stats', { method: 'POST' }),
  clearCache: () => request<{ ok: boolean; cleared: UInt64 }>('/__literouter/cache/clear', { method: 'POST' }),
  shutdown: () => request<{ ok: boolean }>('/__literouter/shutdown', { method: 'POST' }),
  probe: (provider: string) =>
    request<ProviderProbe>('/__literouter/probe', {
      method: 'POST',
      body: JSON.stringify({ provider }),
    }),
  models: () => request<{ data: ModelInfo[] }>('/v1/models'),
}
