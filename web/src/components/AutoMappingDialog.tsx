import { LoaderCircle, Radio, Search, WandSparkles } from 'lucide-react'
import { useEffect, useRef, useState } from 'react'
import { toast } from 'sonner'

import { Button } from '@/components/ui/button'
import { Dialog, DialogContent, DialogDescription, DialogFooter, DialogHeader, DialogTitle } from '@/components/ui/dialog'
import { Input } from '@/components/ui/input'
import { buildMappingPreview, mappingIssue, mappingRoutes, mappingSourceKey, type MappingPreview, type MappingProposal } from '@/lib/auto-mapping'
import { useI18n } from '@/lib/i18n'
import { probeSucceeded } from '@/lib/live-state'
import { canProbeProvider, mergeModels } from '@/lib/provider-route-edit'
import { useStore } from '@/store'

interface Preview extends MappingPreview { source: string }
interface DiscoveryStatus { provider: string; count: number | null }

export function AutoMappingDialog({ onClose }: { onClose: () => void }) {
  const { working, loaded, probe, update } = useStore()
  const { t } = useI18n()
  const [preview, setPreview] = useState<Preview>(() => ({
    ...buildMappingPreview(working?.providers ?? [], working?.routes ?? []),
    source: working ? mappingSourceKey(working) : '',
  }))
  const [query, setQuery] = useState('')
  const [limit, setLimit] = useState(40)
  const [progress, setProgress] = useState<{ done: number; total: number } | null>(null)
  const [discovery, setDiscovery] = useState<DiscoveryStatus[]>([])
  const generation = useRef(0)
  useEffect(() => () => { generation.current++ }, [])

  if (!working) return null
  const source = mappingSourceKey(working)
  const stale = preview.source !== source
  const enabled = working.providers.filter((provider) => provider.enabled)
  const eligible = enabled.filter((provider) => canProbeProvider(provider, loaded?.config.providers.find((saved) => saved.id === provider.id)))
  const issue = mappingIssue(preview.proposals, working.routes)
  const selectedCount = preview.proposals.filter((proposal) => proposal.selected).length
  const search = query.trim().toLowerCase()
  const filtered = preview.proposals.filter((proposal) => [proposal.model, ...proposal.targets.flatMap((target) => [target.provider, target.model])]
    .some((value) => value.toLowerCase().includes(search)))
  const patch = (key: string, changes: Partial<MappingProposal>) => setPreview((current) => ({
    ...current, proposals: current.proposals.map((proposal) => proposal.key === key ? { ...proposal, ...changes } : proposal),
  }))
  const regenerate = () => {
    setPreview({ ...buildMappingPreview(working.providers, working.routes), source })
    setDiscovery([])
  }
  const discover = async () => {
    if (progress || !eligible.length) return
    const run = ++generation.current
    const providers = structuredClone(working.providers)
    const results: DiscoveryStatus[] = []
    let next = 0
    setDiscovery([])
    setProgress({ done: 0, total: eligible.length })
    // Bound concurrent probes so large provider lists do not overwhelm either
    // the gateway's management threads or upstream model-list endpoints.
    const worker = async () => {
      while (next < eligible.length && run === generation.current) {
        const provider = eligible[next++]!
        let count: number | null = null
        try {
          const result = await probe(provider.id)
          if (run !== generation.current) return
          if (probeSucceeded(result)) {
            const models = mergeModels([], result.models)
            count = models.length
            const current = providers.find((item) => item.id === provider.id)!
            current.models = mergeModels(current.models ?? [], models)
          }
        } catch {
          // The store handles authentication/network errors. Keep configured
          // models available and show this provider's failure in the preview.
        }
        if (run !== generation.current) return
        results.push({ provider: provider.id, count })
        setProgress({ done: results.length, total: eligible.length })
      }
    }
    await Promise.all(Array.from({ length: Math.min(3, eligible.length) }, worker))
    if (run !== generation.current) return
    setPreview({ ...buildMappingPreview(providers, working.routes), source })
    setDiscovery(results.sort((a, b) => a.provider.localeCompare(b.provider)))
    setProgress(null)
  }
  const apply = () => {
    if (progress || stale || issue || !selectedCount) return
    const routes = mappingRoutes(preview.proposals)
    update((draft) => {
      // Recheck inside the functional update to avoid applying stale targets
      // if a config refresh was queued between rendering and clicking Apply.
      if (mappingSourceKey(draft) === preview.source) draft.routes.push(...routes)
    })
    toast.success(t('autoMappingApplied', { n: routes.length }))
    onClose()
  }

  return (
    <Dialog open onOpenChange={(open) => { if (!open) onClose() }}>
      <DialogContent className="flex max-h-[calc(100dvh-2rem)] flex-col gap-0 overflow-hidden p-0 sm:max-w-3xl">
        <DialogHeader className="border-b px-5 py-5 text-left sm:px-6">
          <DialogTitle className="flex items-center gap-2"><WandSparkles className="size-5 text-primary" />{t('autoMappingTitle')}</DialogTitle>
          <DialogDescription className="mt-2 text-xs leading-relaxed">{t('autoMappingDescription')}</DialogDescription>
        </DialogHeader>
        <div className="min-h-0 space-y-4 overflow-y-auto px-5 py-5 sm:px-6">
          <div className="space-y-3 rounded-xl border bg-muted/20 p-4">
            <p className="text-xs leading-relaxed text-muted-foreground">{t('autoMappingRules')}</p>
            <div className="flex flex-wrap items-center gap-2">
              <Button variant="outline" size="sm" disabled={!!progress || !eligible.length} onClick={() => void discover()}>
                {progress ? <LoaderCircle className="size-4 animate-spin" /> : <Radio className="size-4" />}
                {progress ? t('autoMappingProgress', progress) : t('autoMappingDiscover')}
              </Button>
              <Button variant="ghost" size="sm" disabled={!!progress} onClick={regenerate}>{t('autoMappingConfigured')}</Button>
            </div>
            <p className="text-xs text-muted-foreground">{t('autoMappingDiscoveryHint')}</p>
            {enabled.length > eligible.length ? <p className="text-xs text-muted-foreground">{t('autoMappingUnsaved', { n: enabled.length - eligible.length })}</p> : null}
            {discovery.length ? <details className="text-xs"><summary className="cursor-pointer">{t('autoMappingDiscoverySummary', { n: discovery.length, failed: discovery.filter((result) => result.count === null).length })}</summary>
              <ul className="mt-2 max-h-32 space-y-1 overflow-y-auto">{discovery.map((result) => <li key={result.provider} className={result.count === null ? 'text-warn' : 'text-muted-foreground'}>
                <span className="font-mono">{result.provider}</span> · {result.count === null ? t('autoMappingDiscoveryFailed') : t('autoMappingDiscovered', { n: result.count })}
              </li>)}</ul>
            </details> : null}
          </div>
          {stale ? <p role="alert" className="text-sm text-destructive">{t('autoMappingStale')}</p> : null}
          <p className="text-xs text-muted-foreground" aria-live="polite">{t('autoMappingSummary', { n: preview.proposals.length, selected: selectedCount, skipped: preview.skipped })}</p>
          {preview.proposals.length ? <>
            <div className="flex flex-wrap items-center gap-2">
              <div className="relative min-w-40 flex-1">
                <Search aria-hidden className="absolute top-1/2 left-3 size-4 -translate-y-1/2 text-muted-foreground" />
                <Input value={query} onChange={(event) => { setQuery(event.target.value); setLimit(40) }} aria-label={t('managementSearchRoutes')} placeholder={t('managementSearchRoutes')} className="pl-9" />
              </div>
              <Button size="sm" variant="ghost" disabled={!!progress || stale} onClick={() => setPreview((current) => ({ ...current, proposals: current.proposals.map((proposal) => ({ ...proposal, selected: true })) }))}>{t('managementSelectAllModels')}</Button>
              <Button size="sm" variant="ghost" disabled={!!progress || stale} onClick={() => setPreview((current) => ({ ...current, proposals: current.proposals.map((proposal) => ({ ...proposal, selected: false })) }))}>{t('autoMappingSelectNone')}</Button>
            </div>
            <fieldset disabled={!!progress || stale} className="space-y-3 disabled:opacity-60">
              <legend className="sr-only">{t('autoMappingTitle')}</legend>
              {filtered.slice(0, limit).map((proposal, index) => <article key={proposal.key} className="space-y-3 rounded-xl border p-3">
                <div className="flex items-center gap-3">
                  <input type="checkbox" checked={proposal.selected} aria-label={t('autoMappingSelectModel', { model: proposal.model })} onChange={(event) => patch(proposal.key, { selected: event.target.checked })} />
                  <label className="min-w-0 flex-1 space-y-1 text-xs text-muted-foreground">
                    <span>{t('managementPublicModel')}</span>
                    <Input value={proposal.model} disabled={!proposal.selected} onChange={(event) => patch(proposal.key, { model: event.target.value })} className="h-9 font-mono text-xs" aria-label={t('autoMappingName', { n: index + 1 })} />
                  </label>
                </div>
                <ol className="space-y-1.5 pl-6">{proposal.targets.map((target, at) => <li key={`${target.provider}\0${target.model}`}>
                  <label className="flex cursor-pointer items-start gap-2 text-xs">
                    <input type="checkbox" className="mt-0.5" checked={target.selected} disabled={!proposal.selected} onChange={(event) => patch(proposal.key, { targets: proposal.targets.map((item, position) => position === at ? { ...item, selected: event.target.checked } : item) })} />
                    <span className="break-all font-mono"><span className="text-muted-foreground">{target.provider}</span> → {target.model}</span>
                  </label>
                </li>)}</ol>
              </article>)}
            </fieldset>
            {!filtered.length ? <p className="py-4 text-center text-sm text-muted-foreground">{t('managementNoMatches')}</p> : null}
            {filtered.length > limit ? <Button variant="outline" size="sm" onClick={() => setLimit((current) => current + 40)}>{t('autoMappingShowMore', { n: filtered.length - limit })}</Button> : null}
          </> : <p className="rounded-xl border border-dashed p-6 text-center text-sm text-muted-foreground">{t('autoMappingEmpty')}</p>}
          {issue ? <p role="alert" className="text-xs text-destructive">{t(issue.key, issue.values)}</p> : null}
        </div>
        <DialogFooter className="border-t px-5 py-4 sm:px-6">
          <Button variant="outline" onClick={onClose}>{t('cancel')}</Button>
          <Button disabled={!!progress || stale || !!issue || !selectedCount} onClick={apply}>{t('autoMappingApply', { n: selectedCount })}</Button>
        </DialogFooter>
      </DialogContent>
    </Dialog>
  )
}
