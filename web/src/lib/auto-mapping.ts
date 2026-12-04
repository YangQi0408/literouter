import type { AppConfig, ProviderConfig, RouteConfig } from '@/lib/api'
import { matchModelPattern } from '@/lib/provider-route-edit'

export interface MappingTarget { provider: string; model: string; selected: boolean }
export interface MappingProposal { key: string; model: string; selected: boolean; targets: MappingTarget[] }
export interface MappingPreview { proposals: MappingProposal[]; skipped: number }

// Strip only a known vendor namespace paired with its own model family. Custom
// namespaces, fine-tunes, dates, quantization and capability suffixes stay intact.
const namespaces: [RegExp, RegExp][] = [
  [/^openai\//i, /^(?:gpt|chatgpt|o[1-9])(?:[-_.\d]|$)/i],
  [/^anthropic\//i, /^claude[-_.]/i],
  [/^(?:google\/|models\/)/i, /^gemini[-_.]/i],
  [/^deepseek\//i, /^deepseek[-_.]/i],
  [/^qwen\//i, /^qwen(?:[-_.\d]|$)/i],
  [/^(?:meta-llama|meta)\//i, /^llama(?:[-_.\d]|$)/i],
  [/^mistralai\//i, /^(?:mistral|mixtral|codestral|devstral|ministral)[-_.]/i],
]
const knownFamily = /^(?:gpt|chatgpt|o[1-9]|claude|gemini|deepseek|qwen|llama|mistral|mixtral|codestral|devstral|ministral)(?:[-_.\d]|$)/i
const compare = (a: string, b: string) => a < b ? -1 : a > b ? 1 : 0

function modelIdentity(raw: string): { key: string; name: string; prefixed: boolean } {
  const original = raw.trim()
  let name = original
  for (const [prefix, family] of namespaces) {
    const stripped = name.replace(prefix, '')
    if (stripped !== name && family.test(stripped)) { name = stripped; break }
  }
  // Unknown names and path-like identifiers require an exact match. In
  // particular, do not confuse a user fine-tune with its base model.
  if (!knownFamily.test(name) || /[/:]/.test(name)) return { key: `exact:${original}`, name: original, prefixed: false }
  name = name.toLowerCase().replace(/[_\s]+/g, '-')
  return { key: `known:${name.replace(/\./g, '-')}`, name, prefixed: name !== original.toLowerCase().replace(/[_\s]+/g, '-') }
}

export function buildMappingPreview(providers: ProviderConfig[], routes: RouteConfig[]): MappingPreview {
  const groups = new Map<string, { names: ReturnType<typeof modelIdentity>[]; targets: MappingTarget[] }>()
  // Same priority/weight/declaration tie-breaks as automatic routing. Explicit
  // targets preserve this order once the proposal becomes a saved route.
  const ordered = providers.filter((provider) => provider.enabled && provider.id.trim())
    .map((provider, index) => ({ provider, index }))
    .sort((a, b) => a.provider.priority - b.provider.priority || b.provider.weight - a.provider.weight || a.index - b.index)
  for (const { provider } of ordered) {
    for (const model of [...new Set(provider.models ?? [])].sort(compare)) {
      if (!model.trim() || model !== model.trim() || model.includes('*')) continue
      const identity = modelIdentity(model)
      const group = groups.get(identity.key) ?? { names: [], targets: [] }
      group.names.push(identity)
      if (!group.targets.some((target) => target.provider === provider.id && target.model === model)) {
        group.targets.push({ provider: provider.id, model, selected: false })
      }
      groups.set(identity.key, group)
    }
  }
  const existing = new Set(routes.filter((route) => !route.model.includes('*')).map((route) => modelIdentity(route.model).key))
  const proposals: MappingProposal[] = []
  let skipped = 0
  for (const [key, group] of groups) {
    group.names.sort((a, b) => Number(a.prefixed) - Number(b.prefixed) || Number(b.name.includes('.')) - Number(a.name.includes('.')) || compare(a.name, b.name))
    const model = group.names[0]!.name
    if (existing.has(key) || routes.some((route) => matchModelPattern(route.model, model)
      || group.targets.some((target) => matchModelPattern(route.model, target.model)))) { skipped++; continue }
    const selectedProviders = new Set<string>()
    // If one provider advertises several spellings, prefer the public spelling
    // and select only one. Additional same-provider fallbacks require opt-in.
    const exactProviders = new Set(group.targets.filter((target) => target.model === model).map((target) => target.provider))
    for (const target of group.targets) {
      if (selectedProviders.has(target.provider) || (exactProviders.has(target.provider) && target.model !== model)) continue
      target.selected = true
      selectedProviders.add(target.provider)
    }
    proposals.push({ key, model, selected: true, targets: group.targets })
  }
  return { proposals: proposals.sort((a, b) => compare(a.model, b.model)), skipped }
}

export function mappingRoutes(proposals: MappingProposal[]): RouteConfig[] {
  return proposals.filter((proposal) => proposal.selected).map((proposal) => ({
    model: proposal.model.trim(), enabled: true, policy: '',
    targets: proposal.targets.filter((target) => target.selected).map(({ provider, model }) => ({ provider, model })),
  }))
}

/** Validate the whole selection before adding any routes, including edited names. */
export function mappingIssue(proposals: MappingProposal[], existing: RouteConfig[]): { key: string; values?: Record<string, string | number> } | null {
  const names = new Set<string>()
  for (const route of mappingRoutes(proposals)) {
    if (!route.model || route.model.includes('*')) return { key: 'autoMappingInvalidName' }
    if (!route.targets.length) return { key: 'autoMappingNoTargets', values: { model: route.model } }
    if (names.has(route.model) || existing.some((item) => matchModelPattern(item.model, route.model))) {
      return { key: 'autoMappingConflict', values: { model: route.model } }
    }
    names.add(route.model)
  }
  return null
}

/** Ignore telemetry/server edits but invalidate previews after any routing or
 * provider edit, including secret/connection changes while discovery is running. */
export const mappingSourceKey = (config: AppConfig): string => JSON.stringify([config.providers, config.routes])
