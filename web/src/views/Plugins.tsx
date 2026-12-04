import { ArrowLeft, Braces, FileCode, FolderOpen, LogIn, Plus, RefreshCw, Trash2 } from 'lucide-react'
import { useEffect, useRef, useState } from 'react'
import { toast } from 'sonner'

import { Badge } from '@/components/ui/badge'
import { PluginActions } from '@/components/PluginActions'
import { PluginLogin } from '@/components/PluginLogin'
import { PluginOptions } from '@/components/PluginOptions'
import { Button } from '@/components/ui/button'
import { Dialog, DialogContent, DialogDescription, DialogFooter, DialogHeader, DialogTitle } from '@/components/ui/dialog'
import { Switch } from '@/components/ui/switch'
import { Input } from '@/components/ui/input'
import { api, type PluginList, type PluginMarketEntry } from '@/lib/api'
import { useI18n } from '@/lib/i18n'
import { selectPluginFiles } from '@/lib/plugin-upload'
import { pluginLabel } from '@/lib/plugin-options'
import { useStore } from '@/store'
import { PluginMarket } from './PluginMarket'

export function Plugins() {
  const { t, lang } = useI18n()
  const { loaded, refresh } = useStore()
  const [list, setList] = useState<PluginList | null>(null)
  const [optionsId, setOptionsId] = useState<string | null>(null)
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')
  const [installOpen, setInstallOpen] = useState(false)
  const [selection, setSelection] = useState<ReturnType<typeof selectPluginFiles>>(null)
  const [installId, setInstallId] = useState('')
  const [installError, setInstallError] = useState('')
  const [view, setView] = useState<'installed' | 'discover'>('installed')
  const [marketEntry, setMarketEntry] = useState<PluginMarketEntry | null>(null)
  const [loginId, setLoginId] = useState<string | null>(null)
  const [removeId, setRemoveId] = useState<string | null>(null)
  const [removeError, setRemoveError] = useState('')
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

  async function change(action: () => Promise<PluginList>) {
    setBusy(true)
    setError('')
    try {
      setList(await action())
      await refresh()
    } catch (err) {
      setError(String(err))
    } finally {
      setBusy(false)
    }
  }

  async function installMarketEntry() {
    if (!marketEntry || busy) return
    setBusy(true)
    setInstallError('')
    try {
      const result = await api.installMarketPlugin(marketEntry.id)
      setList(result)
      setMarketEntry(null)
      toast.success(t('pluginInstalled', { id: result.installed }))
    } catch (err) {
      setInstallError(err instanceof Error ? t(err.message) : String(err))
    } finally {
      setBusy(false)
    }
  }

  async function removePlugin() {
    if (!removeId || busy) return
    setBusy(true)
    setRemoveError('')
    try {
      const result = await api.removePlugin(removeId)
      setList(result)
      setRemoveId(null)
      if (result.cleanup_pending) toast.warning(t('pluginRemoveCleanup'))
      else toast.success(t('pluginRemoved', { id: removeId }))
      await refresh()
    } catch (err) {
      setRemoveError(err instanceof Error ? t(err.message) : String(err))
    } finally {
      setBusy(false)
    }
  }

  const selectedPlugin = list?.plugins.find((plugin) => plugin.id === optionsId)
  const loginPlugin = list?.plugins.find((plugin) => plugin.id === loginId && plugin.login)
  async function saveOptions(options: Record<string, unknown>) {
    if (!selectedPlugin) return
    setList(await api.setPlugin(selectedPlugin.id, { options }))
    await refresh()
    toast.success(t('pluginOptionsSaved'))
    if (!selectedPlugin.ui?.page) setOptionsId(null)
  }

  if (selectedPlugin?.ui?.page) return <section className="min-w-0 space-y-5">
    <Button size="sm" variant="ghost" onClick={() => setOptionsId(null)}><ArrowLeft className="size-4" />{t('tabPlugins')}</Button>
    <h1 className="break-words text-2xl font-semibold">{pluginLabel(selectedPlugin.ui.title, lang)}</h1>
    <div className="max-w-2xl space-y-4 border-t py-4">
      <PluginActions key={`${selectedPlugin.id}-actions`} plugin={selectedPlugin} />
      <PluginOptions key={selectedPlugin.id} plugin={selectedPlugin} onSave={saveOptions} />
    </div>
  </section>

  return (
    <section className="space-y-5">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <h1 className="text-2xl font-semibold">{t('tabPlugins')}</h1>
        <div className="flex flex-wrap gap-2">
          <Button variant="outline" size="sm" disabled={busy} onClick={() => void change(api.plugins)}>{t('pluginRefreshStatus')}</Button>
          <Button variant="outline" size="sm" disabled={busy || list?.supported === false} onClick={() => void change(api.reloadPlugins)}>
            <RefreshCw className="size-4" />{t('pluginReload')}
          </Button>
          <Button size="sm" disabled={busy || !list?.supported} onClick={() => {
            setSelection(null); setInstallId(''); setInstallError(''); setInstallOpen(true)
          }}><Plus className="size-4" />{t('pluginInstall')}</Button>
        </div>
      </div>
      {error && <p role="alert" className="break-words text-sm text-destructive">{error}</p>}
      <div className="flex gap-2 border-b pb-2" role="group" aria-label={t('tabPlugins')}>
        <Button size="sm" variant={view === 'installed' ? 'secondary' : 'ghost'} aria-pressed={view === 'installed'} onClick={() => setView('installed')}>
          {t('pluginMarketInstalled')}
        </Button>
        <Button size="sm" variant={view === 'discover' ? 'secondary' : 'ghost'} aria-pressed={view === 'discover'} onClick={() => setView('discover')}>
          {t('pluginMarketDiscover')}
        </Button>
      </div>
      {view === 'discover' ? <PluginMarket installed={new Set(list?.plugins.map((p) => p.id))} busy={busy || !list?.supported}
        onInstall={(entry) => { setInstallError(''); setMarketEntry(entry) }} /> : <>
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
                {plugin.login_status && <p className="text-xs text-muted-foreground">{t(`pluginCredential.${plugin.login_status}`)}</p>}
                {plugin.error && <p className="break-words text-xs text-destructive">{t(plugin.error)}</p>}
                {(plugin.providers ?? []).map((provider) => <div key={provider.key} className="break-all font-mono text-xs text-muted-foreground">{provider.key}</div>)}
              </div>
              <div className="flex items-center gap-3">
                {plugin.login && <Button variant="outline" size="sm" disabled={busy} onClick={() => setLoginId(plugin.id)}>
                  <LogIn className="size-4" />{t('pluginLogin')}
                </Button>}
                <Button variant="ghost" size="icon" disabled={busy || !list.supported} aria-label={t('pluginOptions')} title={t('pluginOptions')} onClick={() => {
                  setOptionsId(plugin.id)
                }}><Braces className="size-4" /></Button>
                <Switch aria-label={`${t('pluginEnabled')}: ${plugin.id}`} checked={plugin.enabled} disabled={busy || !list.supported}
                  onCheckedChange={(enabled) => void change(() => api.setPlugin(plugin.id, { enabled }))} />
                <Button variant="ghost" size="icon" disabled={busy || !list.supported} className="text-destructive"
                  aria-label={`${t('pluginRemove')}: ${plugin.id}`} title={t('pluginRemove')} onClick={() => {
                    setRemoveError(''); setRemoveId(plugin.id)
                  }}><Trash2 className="size-4" /></Button>
              </div>
            </li>
          ))}
        </ul>
      )}
      </>}
      {loginPlugin && <PluginLogin key={loginPlugin.id} plugin={loginPlugin} onClose={() => { setLoginId(null); void change(api.plugins) }} />}
      <Dialog open={removeId !== null} onOpenChange={(open) => { if (!open && !busy) setRemoveId(null) }}>
        <DialogContent>
          <DialogHeader>
            <DialogTitle>{t('pluginRemove')}</DialogTitle>
            <DialogDescription className="break-all">{t('pluginConfirmRemove', { id: removeId ?? '' })}</DialogDescription>
          </DialogHeader>
          {removeError && <p role="alert" className="break-words text-sm text-destructive">{removeError}</p>}
          <DialogFooter>
            <Button variant="outline" disabled={busy} autoFocus onClick={() => setRemoveId(null)}>{t('cancel')}</Button>
            <Button variant="destructive" disabled={busy} onClick={() => void removePlugin()}>
              <Trash2 className="size-4" />{t(busy ? 'pluginRemoving' : 'pluginRemove')}
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>
      <Dialog open={!!marketEntry} onOpenChange={(open) => { if (!open && !busy) setMarketEntry(null) }}>
        <DialogContent>
          <DialogHeader>
            <DialogTitle>{t('pluginInstall')}</DialogTitle>
            <DialogDescription>{t('pluginInstallDisabled')}</DialogDescription>
          </DialogHeader>
          <p className="break-all font-mono text-sm">{marketEntry?.id} · {marketEntry?.version} · {marketEntry?.source}</p>
          {installError && <p role="alert" className="break-words text-sm text-destructive">{installError}</p>}
          <DialogFooter>
            <Button variant="outline" disabled={busy} onClick={() => setMarketEntry(null)}>{t('cancel')}</Button>
            <Button disabled={busy} onClick={() => void installMarketEntry()}>{t(busy ? 'pluginInstalling' : 'pluginInstall')}</Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>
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
      <Dialog open={!!selectedPlugin} onOpenChange={(open) => { if (!open) setOptionsId(null) }}>
        <DialogContent className="max-h-[85dvh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle>{t('pluginOptions')}</DialogTitle>
            <DialogDescription className="break-all font-mono">{selectedPlugin?.id}</DialogDescription>
          </DialogHeader>
          {selectedPlugin && <PluginActions key={`${selectedPlugin.id}-actions`} plugin={selectedPlugin} />}
          {selectedPlugin && <PluginOptions key={selectedPlugin.id} plugin={selectedPlugin} onSave={saveOptions} />}
        </DialogContent>
      </Dialog>
    </section>
  )
}
