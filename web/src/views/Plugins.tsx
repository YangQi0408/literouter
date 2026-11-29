import { Braces, FileCode, FolderOpen, Plus, RefreshCw } from 'lucide-react'
import { useEffect, useRef, useState } from 'react'
import { toast } from 'sonner'

import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Dialog, DialogContent, DialogDescription, DialogFooter, DialogHeader, DialogTitle } from '@/components/ui/dialog'
import { Switch } from '@/components/ui/switch'
import { Input } from '@/components/ui/input'
import { api, type PluginList } from '@/lib/api'
import { useI18n } from '@/lib/i18n'
import { selectPluginFiles } from '@/lib/plugin-upload'
import { useStore } from '@/store'

export function Plugins() {
  const { t } = useI18n()
  const { loaded, refresh } = useStore()
  const [list, setList] = useState<PluginList | null>(null)
  const [draft, setDraft] = useState<{ id: string; text: string } | null>(null)
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')
  const [draftError, setDraftError] = useState('')
  const [installOpen, setInstallOpen] = useState(false)
  const [selection, setSelection] = useState<ReturnType<typeof selectPluginFiles>>(null)
  const [installId, setInstallId] = useState('')
  const [installError, setInstallError] = useState('')
  const fileInput = useRef<HTMLInputElement>(null)
  const folderInput = useRef<HTMLInputElement>(null)

  function select(files: FileList | null, directory: boolean) {
    if (!files?.length) return
    const value = selectPluginFiles(Array.from(files), directory)
    setSelection(value)
    setInstallError(value ? '' : t('pluginInstallInvalidFiles'))
  }

  async function install() {
    if (!selection || busy) return
    const id = installId.trim()
    if (id && !/^[a-z0-9_-]{1,45}$/.test(id)) {
      setInstallError(t('pluginInstallInvalidId'))
      return
    }
    setBusy(true)
    setInstallError('')
    try {
      const decoder = new TextDecoder('utf-8', { fatal: true })
      const files = await Promise.all(selection.files.map(async ({ path, file }) => ({
        path, source: decoder.decode(await file.arrayBuffer()),
      }))).catch(() => { throw new Error(t('pluginInstallInvalidFiles')) })
      const result = await api.installPlugin({ id: id || undefined, folder: selection.folder, files })
      setList(result)
      setInstallOpen(false)
      toast.success(t('pluginInstalled', { id: result.installed }))
    } catch (err) {
      setInstallError(err instanceof Error ? t(err.message) : String(err))
    } finally {
      setBusy(false)
    }
  }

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
        <div className="flex flex-wrap gap-2">
          <Button variant="outline" size="sm" disabled={busy || list?.supported === false} onClick={() => void change(api.reloadPlugins)}>
            <RefreshCw className="size-4" />{t('pluginReload')}
          </Button>
          <Button size="sm" disabled={busy || !list?.supported} onClick={() => {
            setSelection(null); setInstallId(''); setInstallError(''); setInstallOpen(true)
          }}><Plus className="size-4" />{t('pluginInstall')}</Button>
        </div>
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
      <Dialog open={installOpen} onOpenChange={(open) => { if (!busy) setInstallOpen(open) }}>
        <DialogContent>
          <DialogHeader>
            <DialogTitle>{t('pluginInstall')}</DialogTitle>
            <DialogDescription>{t('pluginInstallDisabled')}</DialogDescription>
          </DialogHeader>
          <div className="flex flex-wrap gap-2">
            <Button variant="outline" disabled={busy} onClick={() => fileInput.current?.click()}><FileCode className="size-4" />{t('pluginChooseFile')}</Button>
            <Button variant="outline" disabled={busy} onClick={() => folderInput.current?.click()}><FolderOpen className="size-4" />{t('pluginChooseFolder')}</Button>
          </div>
          <input ref={fileInput} hidden type="file" accept=".js,.mjs" onChange={(event) => { select(event.target.files, false); event.target.value = '' }} />
          <input ref={folderInput} hidden type="file" multiple {...{ webkitdirectory: '' }} onChange={(event) => { select(event.target.files, true); event.target.value = '' }} />
          {selection && <p className="break-all text-sm text-muted-foreground" role="status">{selection.folder ?? selection.files[0]?.path} · {t('pluginFiles', { count: String(selection.files.length) })}</p>}
          <label className="space-y-1.5 text-sm font-medium">
            <span>{t('pluginInstallId')}</span>
            <Input value={installId} maxLength={45} disabled={busy} onChange={(event) => setInstallId(event.target.value)} />
          </label>
          {installError && <p role="alert" className="break-words text-sm text-destructive">{installError}</p>}
          <DialogFooter>
            <Button variant="outline" disabled={busy} onClick={() => setInstallOpen(false)}>{t('cancel')}</Button>
            <Button disabled={!selection || busy} onClick={() => void install()}>{t(busy ? 'pluginInstalling' : 'pluginInstall')}</Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>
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
