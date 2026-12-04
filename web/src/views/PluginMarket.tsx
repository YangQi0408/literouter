import { ArrowUpRight, Download, Search } from 'lucide-react'
import { useEffect, useState } from 'react'

import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Input } from '@/components/ui/input'
import { Select, SelectContent, SelectItem, SelectTrigger, SelectValue } from '@/components/ui/select'
import { api, type PluginMarketEntry } from '@/lib/api'
import { useI18n } from '@/lib/i18n'

export function PluginMarket({ installed, busy, onInstall }: {
  installed: ReadonlySet<string>
  busy: boolean
  onInstall: (entry: PluginMarketEntry) => void
}) {
  const { t } = useI18n()
  const [entries, setEntries] = useState<PluginMarketEntry[] | null>(null)
  const [error, setError] = useState(false)
  const [attempt, setAttempt] = useState(0)
  const [query, setQuery] = useState('')
  const [kind, setKind] = useState('all')

  useEffect(() => {
    let current = true
    void api.pluginMarket().then(
      (result) => { if (current) setEntries(result.entries) },
      () => { if (current) setError(true) },
    )
    return () => { current = false }
  }, [attempt])

  if (error) return <div className="flex flex-wrap items-center gap-3">
    <p role="alert" className="text-sm text-destructive">{t('pluginMarketError')}</p>
    <Button size="sm" variant="outline" onClick={() => { setError(false); setAttempt((n) => n + 1) }}>{t('retry')}</Button>
  </div>
  if (!entries) return <p role="status" className="text-sm text-muted-foreground">{t('pluginLoading')}</p>

  const search = query.trim().toLowerCase()
  const visible = entries.filter((entry) => (kind === 'all' || kind === entry.kind) &&
    `${entry.id} ${entry.source} ${t(`pluginMarket.${entry.id}`)}`.toLowerCase().includes(search))

  return <div className="space-y-4">
    <div className="flex flex-wrap gap-2">
      <div className="relative min-w-0 flex-1 sm:max-w-xs">
        <Search className="pointer-events-none absolute left-3 top-2.5 size-4 text-muted-foreground" />
        <Input className="pl-9" aria-label={t('pluginMarketSearch')} placeholder={t('pluginMarketSearch')}
          value={query} onChange={(event) => setQuery(event.target.value)} />
      </div>
      <Select value={kind} onValueChange={setKind}>
        <SelectTrigger className="w-auto" aria-label={t('pluginMarketKind')}><SelectValue /></SelectTrigger>
        <SelectContent>
          <SelectItem value="all">{t('pluginMarketAll')}</SelectItem>
          <SelectItem value="middleware">{t('pluginMarketMiddleware')}</SelectItem>
          <SelectItem value="provider">{t('pluginProvider')}</SelectItem>
        </SelectContent>
      </Select>
    </div>
    {visible.length === 0 ? <p className="text-sm text-muted-foreground">{t('pluginMarketEmpty')}</p> : (
      <ul className="divide-y border-y" aria-label={t('pluginMarketDiscover')}>
        {visible.map((entry) => <li key={entry.id} className="flex flex-wrap items-center justify-between gap-x-6 gap-y-2 py-3">
          <div className="min-w-0 flex-1 basis-56 space-y-1">
            <div className="flex flex-wrap items-center gap-2">
              <span className="break-all font-mono text-sm font-medium">{entry.id}</span>
              <Badge variant="secondary">{t(entry.kind === 'provider' ? 'pluginProvider' : 'pluginMarketMiddleware')}</Badge>
            </div>
            <p className="text-sm text-muted-foreground">{t(`pluginMarket.${entry.id}`)}</p>
            <p className="text-xs text-muted-foreground">{entry.source} · {entry.version}</p>
          </div>
          <div className="flex flex-wrap items-center gap-2">
            <Button size="icon" variant="ghost" asChild>
              <a href={entry.url} target="_blank" rel="noopener noreferrer" aria-label={t('pluginMarketSource')} title={t('pluginMarketSource')}>
                <ArrowUpRight className="size-4" />
              </a>
            </Button>
            {installed.has(entry.id) ? <span className="text-sm text-muted-foreground">{t('pluginMarketInstalled')}</span> : (
              <Button size="sm" variant="outline" disabled={busy} onClick={() => onInstall(entry)}>
                <Download className="size-4" />{t('pluginInstall')}
              </Button>
            )}
          </div>
        </li>)}
      </ul>
    )}
  </div>
}
