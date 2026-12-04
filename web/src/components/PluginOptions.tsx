import { Braces, List, Plus, Save, Trash2 } from 'lucide-react'
import { useState } from 'react'

import { Button } from '@/components/ui/button'
import { ModelMapPreview } from '@/components/ModelMapPreview'
import { Input } from '@/components/ui/input'
import { Switch } from '@/components/ui/switch'
import type { PluginInfo } from '@/lib/api'
import { useI18n } from '@/lib/i18n'
import { pluginFormOptions, pluginLabel, readPluginOptions } from '@/lib/plugin-options'

type Row = [string, string]
const asRows = (value: unknown): Row[] => value && typeof value === 'object' && !Array.isArray(value)
  ? Object.entries(value).filter((pair): pair is Row => typeof pair[1] === 'string') : []

export function PluginOptions({ plugin, onSave }: {
  plugin: PluginInfo
  onSave: (options: Record<string, unknown>) => Promise<void>
}) {
  const { t, lang } = useI18n()
  const fields = plugin.ui?.fields ?? []
  const [options, setOptions] = useState(() => pluginFormOptions(plugin))
  const [maps, setMaps] = useState<Record<string, Row[]>>({})
  const [jsonMode, setJsonMode] = useState(!fields.length)
  const [text, setText] = useState(() => JSON.stringify(plugin.options, null, 2))
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')
  const set = (key: string, value: unknown) => setOptions((old) => ({ ...old, [key]: value }))

  function formValue() {
    const value = { ...options }
    for (const [key, rows] of Object.entries(maps)) {
      const pairs = rows.map(([name, entry]) => [name.trim(), entry] as const)
      if (pairs.some(([name]) => !name) || new Set(pairs.map(([name]) => name)).size !== pairs.length) {
        throw new Error('pluginOptionMapKeys')
      }
      value[key] = Object.fromEntries(pairs)
    }
    return value
  }

  function switchMode() {
    try {
      if (jsonMode) {
        setOptions(pluginFormOptions({ id: plugin.id, options: readPluginOptions(text) }))
        setMaps({})
      } else setText(JSON.stringify(formValue(), null, 2))
      setJsonMode(!jsonMode)
      setError('')
    } catch { setError(jsonMode ? 'pluginOptionsInvalid' : 'pluginOptionMapKeys') }
  }

  async function save() {
    setError('')
    let value: Record<string, unknown>
    try { value = jsonMode ? readPluginOptions(text) : formValue() }
    catch { setError(jsonMode ? 'pluginOptionsInvalid' : 'pluginOptionMapKeys'); return }
    setBusy(true)
    try { await onSave(value) }
    catch (err) { setError(err instanceof Error ? err.message : String(err)) }
    finally { setBusy(false) }
  }

  return <form className="min-w-0 space-y-4" onSubmit={(event) => { event.preventDefault(); void save() }}>
    {jsonMode ? <textarea aria-label={t('pluginOptions')} className="min-h-48 w-full rounded-md border bg-background p-3 font-mono text-sm"
      value={text} onChange={(event) => setText(event.target.value)} spellCheck={false} disabled={busy} /> : (
      <fieldset disabled={busy} className="min-w-0 space-y-4">
        {fields.map((field) => {
          const label = pluginLabel(field.label, lang)
          const value = options[field.key]
          if (field.type === 'string-map') {
            const rows = maps[field.key] ?? asRows(value)
            const setRows = (next: Row[]) => setMaps((old) => ({ ...old, [field.key]: next }))
            return <fieldset key={field.key} className="min-w-0 space-y-2">
              <legend className="break-words text-sm font-medium">{label}</legend>
              {rows.map(([key, entry], i) => <div key={i} className="grid min-w-0 grid-cols-[minmax(0,1fr)_minmax(0,1fr)_auto] items-center gap-2">
                <Input aria-label={t('pluginOptionMapKey')} placeholder={t('pluginOptionMapKey')} value={key} maxLength={512}
                  onChange={(event) => setRows(rows.map((row, j) => i === j ? [event.target.value, row[1]] : row))} />
                <Input aria-label={t('pluginOptionMapValue')} placeholder={t('pluginOptionMapValue')} value={entry} maxLength={8192}
                  onChange={(event) => setRows(rows.map((row, j) => i === j ? [row[0], event.target.value] : row))} />
                <Button type="button" variant="ghost" size="icon" title={t('pluginOptionRemoveRow')} aria-label={t('pluginOptionRemoveRow')}
                  onClick={() => setRows(rows.filter((_, j) => i !== j))}><Trash2 className="size-4" /></Button>
              </div>)}
              <Button type="button" variant="outline" size="sm" disabled={rows.length >= 256} onClick={() => setRows([...rows, ['', '']])}>
                <Plus className="size-4" />{t('pluginOptionAddRow')}
              </Button>
            </fieldset>
          }
          if (field.type === 'boolean') return <label key={field.key} className="flex min-w-0 items-center gap-3 text-sm">
            <Switch checked={value === true} onCheckedChange={(checked) => set(field.key, checked)} aria-label={label} />
            <span className="break-words">{label}</span>
          </label>
          return <label key={field.key} className="block space-y-1.5 text-sm font-medium">
            <span className="break-words">{label}</span>
            <Input type={field.type === 'number' ? 'number' : 'text'} step="any" maxLength={8192}
              value={typeof value === 'string' || typeof value === 'number' ? value : ''}
              onChange={(event) => {
                const input = event.target
                if (field.type === 'text') set(field.key, input.value)
                else if (!input.value) setOptions(({ [field.key]: _removed, ...old }) => old)
                else if (Number.isFinite(input.valueAsNumber)) set(field.key, input.valueAsNumber)
              }} />
          </label>
        })}
      </fieldset>
    )}
    {plugin.id === 'model-map' && <ModelMapPreview draft={() => jsonMode ? readPluginOptions(text) : formValue()} />}
    {error && <p role="alert" className="break-words text-sm text-destructive">{t(error)}</p>}
    <div className="flex flex-wrap justify-end gap-2">
      {fields.length > 0 && <Button type="button" size="sm" variant="outline" disabled={busy} onClick={switchMode}>
        {jsonMode ? <List className="size-4" /> : <Braces className="size-4" />}{t(jsonMode ? 'pluginOptionForm' : 'pluginOptionJson')}
      </Button>}
      <Button type="submit" size="sm" disabled={busy}><Save className="size-4" />{t(busy ? 'savingChanges' : 'pluginSaveOptions')}</Button>
    </div>
  </form>
}
