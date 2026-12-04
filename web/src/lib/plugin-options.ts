import type { PluginInfo, PluginLabel } from '@/lib/api'

export const pluginLabel = (label: PluginLabel, lang: 'en' | 'zh') => typeof label === 'string' ? label : label[lang] ?? label.en

// Magpie model-map also accepts a flat map. Preserve its rules when a user
// first edits them with the structured editor.
export function pluginFormOptions(plugin: Pick<PluginInfo, 'id' | 'options'>): Record<string, unknown> {
  if (plugin.id !== 'model-map' || Object.hasOwn(plugin.options, 'mapping')) return { ...plugin.options }
  const options = { ...plugin.options }
  const mapping = Object.entries(options).filter(([key, value]) => key !== 'keep_upstream_name' && typeof value === 'string')
  for (const [key] of mapping) delete options[key]
  return { ...options, mapping: Object.fromEntries(mapping) }
}

export function readPluginOptions(text: string): Record<string, unknown> {
  const value: unknown = JSON.parse(text)
  if (!value || typeof value !== 'object' || Array.isArray(value)) throw new Error('pluginOptionsInvalid')
  return value as Record<string, unknown>
}
