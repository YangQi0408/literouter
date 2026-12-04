import { ArrowUpRight, Check, LogIn } from 'lucide-react'
import { useState } from 'react'

import { Button } from '@/components/ui/button'
import { Dialog, DialogContent, DialogDescription, DialogFooter, DialogHeader, DialogTitle } from '@/components/ui/dialog'
import { Input } from '@/components/ui/input'
import { api, ApiError, type PluginInfo, type PluginLoginStatus } from '@/lib/api'
import { useI18n } from '@/lib/i18n'

export function PluginLogin({ plugin, onClose }: { plugin: PluginInfo; onClose: () => void }) {
  const { t } = useI18n()
  const [session, setSession] = useState<{ id: string; url: string; redirect_uri?: string } | null>(null)
  const [callback, setCallback] = useState('')
  const [status, setStatus] = useState<PluginLoginStatus | null>(null)
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')

  async function start() {
    setBusy(true)
    setError('')
    setSession(null)
    setCallback('')
    setStatus(null)
    try {
      const reply = await api.startPluginLogin(plugin.login === 'codex' ? 'codex' : plugin.id)
      setSession(reply)
      setStatus(reply.status)
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err))
    } finally { setBusy(false) }
  }

  async function finish(cancel: boolean) {
    if (!session) return
    setBusy(true)
    setError('')
    try {
      const result = cancel ? await api.cancelPluginLogin(session.id) : await api.completePluginLogin(session.id, callback.trim())
      setStatus(result.status)
      setCallback('')
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err))
      if (err instanceof ApiError && err.status === 404) setStatus('expired')
      else if (!cancel && err instanceof ApiError && err.status === 502) setStatus('failed')
    } finally { setBusy(false) }
  }

  const pending = status === 'pending'
  return <Dialog open onOpenChange={(open) => { if (!open && !busy && !pending) onClose() }}>
    <DialogContent>
      <DialogHeader>
        <DialogTitle>{t('pluginLogin')}</DialogTitle>
        <DialogDescription>{plugin.id}</DialogDescription>
      </DialogHeader>
      {!pending && plugin.login_endpoints && <dl className="space-y-2 text-sm">
        {(['authorize', 'token', 'upstream'] as const).map((key) => <div key={key}>
          <dt className="font-medium">{t(`pluginLoginEndpoint.${key}`)}</dt>
          <dd className="break-all font-mono text-xs text-muted-foreground">{plugin.login_endpoints?.[key]}</dd>
        </div>)}
      </dl>}
      {pending && session && <div className="space-y-3">
        <Button variant="outline" asChild><a href={session.url} target="_blank" rel="noopener noreferrer">
          <ArrowUpRight className="size-4" />{t('pluginLoginAuthorize')}
        </a></Button>
        <label className="block space-y-1.5 text-sm font-medium">
          <span>{t('pluginLoginCallback')}</span>
          <Input value={callback} maxLength={8192} autoComplete="off" spellCheck={false} disabled={busy}
            placeholder={session.redirect_uri ? `${session.redirect_uri}?...` : undefined} onChange={(event) => setCallback(event.target.value)} />
        </label>
      </div>}
      {status && <p role="status" className="text-sm text-muted-foreground">{t(`pluginLogin.${status}`)}</p>}
      {error && <p role="alert" className="break-words text-sm text-destructive">{t(error)}</p>}
      <DialogFooter>
        {pending && session ? <>
          <Button variant="outline" disabled={busy} onClick={() => void finish(true)}>{t('cancel')}</Button>
          <Button disabled={busy || !callback.trim()} onClick={() => void finish(false)}><Check className="size-4" />{t('pluginLoginComplete')}</Button>
        </> : <>
          <Button variant="outline" disabled={busy} onClick={onClose}>{t('cancel')}</Button>
          <Button disabled={busy} onClick={() => void start()}><LogIn className="size-4" />{t('pluginLoginStart')}</Button>
        </>}
      </DialogFooter>
    </DialogContent>
  </Dialog>
}
