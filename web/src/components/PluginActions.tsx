import { LogIn, Play } from 'lucide-react'
import { useState } from 'react'

import { PluginLogin } from '@/components/PluginLogin'
import { Button } from '@/components/ui/button'
import { Dialog, DialogContent, DialogDescription, DialogFooter, DialogHeader, DialogTitle } from '@/components/ui/dialog'
import { api, type PluginAction, type PluginInfo } from '@/lib/api'
import { useI18n } from '@/lib/i18n'
import { pluginLabel } from '@/lib/plugin-options'

export function PluginActions({ plugin }: { plugin: PluginInfo }) {
  const { t, lang } = useI18n()
  const [login, setLogin] = useState(false)
  const [confirm, setConfirm] = useState<PluginAction | null>(null)
  const [pending, setPending] = useState<string | null>(null)
  const [result, setResult] = useState<{ action: PluginAction; values: Record<string, number | boolean> } | null>(null)
  const [error, setError] = useState('')
  const actions = plugin.ui?.actions ?? []
  if (!plugin.enabled || !plugin.login || plugin.error) return null

  async function run(action: PluginAction) {
    setConfirm(null)
    setPending(action.key)
    setError('')
    setResult(null)
    try {
      const { values } = await api.runPluginAction(plugin.id, action.key)
      setResult({ action, values })
    } catch (err) {
      setError(err instanceof Error ? t(err.message) : String(err))
    } finally { setPending(null) }
  }

  return <section className="space-y-3 border-b pb-4">
    <div className="flex flex-wrap gap-2">
      <Button variant="outline" size="sm" disabled={pending !== null} onClick={() => setLogin(true)}>
        <LogIn className="size-4" />{t('pluginLogin')}
      </Button>
      {actions.map((action) => <Button key={action.key} variant="outline" size="sm"
        className="h-auto min-h-8 max-w-full whitespace-normal text-left [overflow-wrap:anywhere]"
        disabled={pending !== null} aria-busy={pending === action.key}
        onClick={() => action.method === 'POST' ? setConfirm(action) : void run(action)}>
        <Play className="size-4 shrink-0" />{pluginLabel(action.label, lang)}
      </Button>)}
    </div>
    {error && <p role="alert" className="break-words text-sm text-destructive">{error}</p>}
    {result && <div role="status" className="space-y-2 text-sm">
      <p className="text-muted-foreground">{t('pluginActionComplete')}</p>
      <dl>{result.action.results?.flatMap(({ key, label }) => {
        if (!Object.hasOwn(result.values, key)) return []
        const value = result.values[key]
        return [<div className="flex flex-wrap justify-between gap-x-3 border-b py-1.5" key={key}>
          <dt className="break-words text-muted-foreground [overflow-wrap:anywhere]">{pluginLabel(label, lang)}</dt>
          <dd className="tabular-nums">{typeof value === 'boolean' ? t(value ? 'pluginActionYes' : 'pluginActionNo') : value?.toLocaleString(lang)}</dd>
        </div>]
      })}</dl>
    </div>}
    {login && <PluginLogin plugin={plugin} onClose={() => setLogin(false)} />}
    <Dialog open={confirm !== null} onOpenChange={(open) => { if (!open) setConfirm(null) }}>
      <DialogContent>
        <DialogHeader>
          <DialogTitle className="break-words">{confirm && pluginLabel(confirm.label, lang)}</DialogTitle>
          <DialogDescription className="break-all font-mono">{confirm && `POST ${plugin.login_endpoints?.upstream ?? ''} · ${confirm.path}`}</DialogDescription>
        </DialogHeader>
        <DialogFooter>
          <Button variant="outline" onClick={() => setConfirm(null)}>{t('cancel')}</Button>
          <Button onClick={() => { if (confirm) void run(confirm) }}>{t('pluginActionRun')}</Button>
        </DialogFooter>
      </DialogContent>
    </Dialog>
  </section>
}
