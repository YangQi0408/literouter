// Match the pinned marketplace model-map rules; never execute plugin code.
export function previewMapping(name: string, options: Record<string, unknown>): string {
  const entries = options.mapping && typeof options.mapping === 'object' ? options.mapping : options
  const exact = new Map<string, string>()
  const patterns: [RegExp, string][] = []
  for (const [key, value] of Object.entries(entries)) {
    if (key === 'keep_upstream_name' || !value || typeof value !== 'string') continue
    const match = /^\/(.+)\/([a-z]*)$/.exec(key)
    if (match) patterns.push([new RegExp(match[1]!, match[2]!.replace('g', '')), value])
    else exact.set(key, value)
  }
  const seen = new Set([name])
  for (let i = 0; i < 16; i++) {
    let next = exact.get(name)
    if (next === undefined) {
      const pattern = patterns.find(([re]) => re.test(name))
      if (pattern) next = name.replace(...pattern)
    }
    if (next === undefined || seen.has(next)) break
    if (next.length > 8192) throw new Error('preview limit')
    name = next
    seen.add(name)
  }
  return name
}
