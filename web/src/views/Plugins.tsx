import { Braces, RefreshCw } from 'lucide-react'
import { useEffect, useState } from 'react'

import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Dialog, DialogContent, DialogDescription, DialogFooter, DialogHeader, DialogTitle } from '@/components/ui/dialog'
import { Switch } from '@/components/ui/switch'
import { api, type PluginList } from '@/lib/api'
import { useI18n } from '@/lib/i18n'
import { useStore } from '@/store'

export function Plugins() {
  const { t } = useI18n()
  const { loaded, refresh } = useStore()
  const [list, setList] = useState<PluginList | null>(null)
  const [draft, setDraft] = useState<{ id: string; text: string } | null>(null)
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')
  const [draftError, setDraftError] = useState('')

  useEffect(() => {
    let current = true
    void api.plugins().then((value) => { if (current) setList(value) }, (err: unknown) => {
      if (current && !(err instanceof DOMException && err.name === 'AbortError')) setError(String(err))
    })
    return () => { current = false }
  }, [loaded?.path])

  async function change(action: () => Promise<PluginList>, close = false) {
    setBusy(true)
    setError('')
    setDraftError('')
    try {
      setList(await action())
      if (close) setDraft(null)
      await refresh()
    } catch (err) {
      if (close) setDraftError(String(err))
      else setError(String(err))
    } finally {
      setBusy(false)
    }
  }

  function save() {
    if (!draft) return
    try {
      const value: unknown = JSON.parse(draft.text)
      if (value === null || typeof value !== 'object' || Array.isArray(value)) throw new Error()
      void change(() => api.setPlugin(draft.id, { options: value as Record<string, unknown> }), true)
    } catch {
      setDraftError(t('pluginOptionsInvalid'))
    }
  }

  return (
    <section className="space-y-5">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <h1 className="text-2xl font-semibold">{t('tabPlugins')}</h1>
        <Button variant="outline" size="sm" disabled={busy || list?.supported === false} onClick={() => void change(api.reloadPlugins)}>
          <RefreshCw className="size-4" />{t('pluginReload')}
        </Button>
      </div>
      {error && <p role="alert" className="break-words text-sm text-destructive">{error}</p>}
      {!list && !error && <p role="status" className="text-sm text-muted-foreground">{t('pluginLoading')}</p>}
      {list?.supported === false && <p className="text-sm text-muted-foreground">{t('pluginUnsupported')}</p>}
      {list?.supported && list.plugins.length === 0 && <p className="text-sm text-muted-foreground">{t('pluginEmpty')}</p>}
      {list && list.plugins.length > 0 && (
        <ul className="divide-y border-y" aria-label={t('tabPlugins')}>
          {list.plugins.map((plugin) => (
            <li key={plugin.id} className="flex flex-wrap items-center justify-between gap-3 py-3">
              <div className="min-w-0 flex-1 space-y-1">
                <div className="flex flex-wrap items-center gap-2">
                  <span className="break-all font-mono text-sm font-medium">{plugin.id}</span>
                  {plugin.provider && <Badge variant="secondary">{t('pluginProvider')}</Badge>}
                </div>
                <div className="text-xs text-muted-foreground">{t('pluginFailures', { count: String(plugin.failures) })}</div>
                {plugin.error && <p className="break-words text-xs text-destructive">{plugin.error}</p>}
                {(plugin.providers ?? []).map((provider) => <div key={provider.key} className="break-all font-mono text-xs text-muted-foreground">{provider.key}</div>)}
              </div>
              <div className="flex items-center gap-3">
                <Button variant="ghost" size="icon" disabled={busy || !list.supported} aria-label={t('pluginOptions')} title={t('pluginOptions')} onClick={() => {
                  setDraftError('')
                  setDraft({ id: plugin.id, text: JSON.stringify(plugin.options, null, 2) })
                }}><Braces className="size-4" /></Button>
                <Switch aria-label={`${t('pluginEnabled')}: ${plugin.id}`} checked={plugin.enabled} disabled={busy || !list.supported}
                  onCheckedChange={(enabled) => void change(() => api.setPlugin(plugin.id, { enabled }))} />
              </div>
            </li>
          ))}
        </ul>
      )}
      <Dialog open={!!draft} onOpenChange={(open) => { if (!open && !busy) setDraft(null) }}>
        <DialogContent>
          <DialogHeader>
            <DialogTitle>{t('pluginOptions')}</DialogTitle>
            <DialogDescription className="break-all font-mono">{draft?.id}</DialogDescription>
          </DialogHeader>
          <textarea aria-label={t('pluginOptions')} className="min-h-48 w-full rounded-md border bg-background p-3 font-mono text-sm"
            value={draft?.text ?? ''} onChange={(event) => setDraft((prev) => prev && { ...prev, text: event.target.value })} spellCheck={false} />
          {draftError && <p role="alert" className="break-words text-sm text-destructive">{draftError}</p>}
          <DialogFooter><Button disabled={busy} onClick={save}>{t('pluginSaveOptions')}</Button></DialogFooter>
        </DialogContent>
      </Dialog>
    </section>
  )
}
