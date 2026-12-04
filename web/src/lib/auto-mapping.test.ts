import { describe, expect, it } from 'vitest'
import { buildMappingPreview, mappingIssue, mappingRoutes, mappingSourceKey } from '@/lib/auto-mapping'
import { makeConfig, makeProvider, makeRoute } from '@/lib/config-fixture'

describe('automatic model mapping', () => {
  it('groups known namespaces and separators but sends the exact upstream IDs', () => {
    const { proposals } = buildMappingPreview([
      makeProvider({ id: 'a', models: ['openai/gpt-4.1', 'anthropic/claude_sonnet_4', 'models/gemini-2.5-pro'] }),
      makeProvider({ id: 'b', models: ['gpt-4.1', 'claude-sonnet-4', 'google/gemini-2-5-pro'] }),
    ], [])
    expect(mappingRoutes(proposals)).toEqual([
      makeRoute({ model: 'claude-sonnet-4', targets: [{ provider: 'a', model: 'anthropic/claude_sonnet_4' }, { provider: 'b', model: 'claude-sonnet-4' }] }),
      makeRoute({ model: 'gemini-2.5-pro', targets: [{ provider: 'a', model: 'models/gemini-2.5-pro' }, { provider: 'b', model: 'google/gemini-2-5-pro' }] }),
      makeRoute({ model: 'gpt-4.1', targets: [{ provider: 'a', model: 'openai/gpt-4.1' }, { provider: 'b', model: 'gpt-4.1' }] }),
    ])
  })

  it('keeps versions, dates, capabilities, unknown namespaces and fine-tunes separate', () => {
    const models = ['gpt-4o', 'gpt-4o-mini', 'gpt-4o-2024-08-06', 'gpt-4o-latest',
      'claude-sonnet-4', 'claude-sonnet-4-thinking', 'claude-sonnet-4-20250514',
      'gemini-2.5-pro', 'gemini-2.5-pro-preview', 'gpt-4.1', 'gpt-4.10',
      'custom/gpt-4o', 'anthropic/gpt-4o', 'ft:gpt-4o:org:custom', 'my_model', 'my-model', 'My-model',
      'qwen3:8b', 'qwen3:32b', 'meta-llama/llama-3.1-8b-instruct', 'meta-llama/llama-3.1-70b-instruct']
    const { proposals } = buildMappingPreview([makeProvider({ models })], [])
    expect(proposals).toHaveLength(models.length)
    expect(proposals.every((proposal) => proposal.targets.length === 1)).toBe(true)
  })

  it('orders targets by priority then descending weight then provider declaration', () => {
    const providers = [
      makeProvider({ id: 'last', priority: 200 }), makeProvider({ id: 'tie-a', priority: 1, weight: 4 }),
      makeProvider({ id: 'low-weight', priority: 1, weight: 2 }), makeProvider({ id: 'tie-b', priority: 1, weight: 4 }),
      makeProvider({ id: 'disabled', enabled: false, priority: 0 }),
    ]
    expect(mappingRoutes(buildMappingPreview(providers, []).proposals)[0]?.targets.map((target) => target.provider))
      .toEqual(['tie-a', 'tie-b', 'low-weight', 'last'])
  })

  it('deduplicates and selects only one spelling per provider by default', () => {
    const { proposals } = buildMappingPreview([makeProvider({ models: ['openai/gpt-4o', 'gpt-4o', 'gpt-4o', '', '*', ' bad '] })], [])
    expect(proposals).toHaveLength(1)
    expect(proposals[0]?.targets).toHaveLength(2)
    expect(mappingRoutes(proposals)[0]?.targets).toEqual([{ provider: 'relay', model: 'gpt-4o' }])
    proposals[0]!.targets.forEach((target) => { target.selected = true })
    expect(mappingRoutes(proposals)[0]?.targets).toHaveLength(2)
  })

  it('preserves explicit, disabled and wildcard routes and is idempotent', () => {
    const providers = [makeProvider({ models: ['openai/gpt-4o', 'claude-sonnet-4', 'gemini-2.5-pro', 'new-model'] })]
    const existing = [makeRoute({ enabled: false }), makeRoute({ model: 'claude-*' }), makeRoute({ model: 'google/gemini-2.5-pro' })]
    const before = structuredClone({ providers, existing })
    const preview = buildMappingPreview(providers, existing)
    expect(preview.skipped).toBe(3)
    expect(preview.proposals.map((proposal) => proposal.model)).toEqual(['new-model'])
    expect(buildMappingPreview(providers, [...existing, ...mappingRoutes(preview.proposals)]).proposals).toEqual([])
    expect({ providers, existing }).toEqual(before)
  })

  it('validates edited names and empty selections and only applies selected entries', () => {
    const { proposals } = buildMappingPreview([makeProvider({ models: ['gpt-4o', 'gpt-4o-mini'] })], [])
    proposals[0]!.model = ' alias '
    expect(mappingRoutes(proposals)[0]?.model).toBe('alias')
    proposals[1]!.model = 'alias'
    expect(mappingIssue(proposals, [])?.key).toBe('autoMappingConflict')
    proposals[1]!.selected = false
    expect(mappingRoutes(proposals)).toHaveLength(1)
    expect(mappingIssue(proposals, [])).toBeNull()
    expect(mappingIssue(proposals, [makeRoute({ model: 'ali*', enabled: false })])?.key).toBe('autoMappingConflict')
    proposals[0]!.targets[0]!.selected = false
    expect(mappingIssue(proposals, [])?.key).toBe('autoMappingNoTargets')
    proposals[0]!.model = '*'
    expect(mappingIssue(proposals, [])?.key).toBe('autoMappingInvalidName')
  })

  it('preserves wildcard routes covering the upstream spelling before normalization', () => {
    const preview = buildMappingPreview([makeProvider({ models: ['openai/gpt-4o', 'gpt-4o'] })], [makeRoute({ model: 'openai/*' })])
    expect(preview).toEqual({ proposals: [], skipped: 1 })
  })

  it('invalidates a preview for routing/connection edits, but not server settings', () => {
    const config = makeConfig()
    const key = mappingSourceKey(config)
    config.server.log_capacity++
    expect(mappingSourceKey(config)).toBe(key)
    config.providers[0]!.api_key = '${CHANGED}'
    expect(mappingSourceKey(config)).not.toBe(key)
  })
})
