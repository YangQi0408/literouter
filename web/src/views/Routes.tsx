import { ArrowDown, ArrowRight, GitBranch, Pencil, Plus, Search, ShieldCheck, Trash2, WandSparkles } from 'lucide-react'
import { useState } from 'react'
import { toast } from 'sonner'

import { RouteDialog, blankRoute } from '@/components/RouteDialog'
import { AutoMappingDialog } from '@/components/AutoMappingDialog'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Input } from '@/components/ui/input'
import { Switch } from '@/components/ui/switch'
import type { RouteConfig } from '@/lib/api'
import { useI18n } from '@/lib/i18n'
import { matchModelPattern } from '@/lib/provider-route-edit'
import { cn } from '@/lib/utils'
import { useStore } from '@/store'

interface Editing {
  index: number
  draft: RouteConfig
  isNew: boolean
}

export function Routes() {
  const { working, update } = useStore()
  const { t } = useI18n()
  const [editing, setEditing] = useState<Editing | null>(null)
  const [query, setQuery] = useState('')
  const [autoMapping, setAutoMapping] = useState(false)

  if (!working) return null
  const routes = working.routes ?? []
  const providers = working.providers ?? []
  const known = new Map(providers.map((provider) => [provider.id, provider]))
  const search = query.trim().toLowerCase()
  const visible = routes.map((route, index) => ({ route, index })).filter(({ route }) =>
    [route.model, route.policy ?? '', ...(route.targets ?? []).flatMap((target) => [target.provider ?? '', target.group ?? '', target.route ?? '', target.model ?? '', target.policy ?? ''])].some((value) => value.toLowerCase().includes(search)),
  )
  const addRoute = () => setEditing({ index: routes.length, draft: blankRoute(), isNew: true })

  return (
    <div className="space-y-6">
      <div className="flex flex-col gap-4 sm:flex-row sm:items-center sm:justify-between">
        <div>
          <div className="flex items-center gap-3"><h1 className="text-2xl font-semibold tracking-tight sm:text-3xl">{t('tabRoutes')}</h1><Badge variant="secondary">{routes.length}</Badge></div>
          <p className="mt-2 text-sm leading-relaxed text-muted-foreground">{t('managementRouteIntro')}</p>
        </div>
        <div className="flex shrink-0 flex-wrap gap-2">
          <Button variant="outline" onClick={() => setAutoMapping(true)}><WandSparkles className="size-4" />{t('autoMappingTitle')}</Button>
          <Button onClick={addRoute}><Plus className="size-4" />{t('newRoute')}</Button>
        </div>
      </div>

      <div className="flex items-start gap-3 rounded-2xl border border-primary/15 bg-primary/5 p-4 sm:p-5">
        <ShieldCheck aria-hidden className="mt-0.5 size-5 shrink-0 text-primary" />
        <div><p className="text-sm font-medium">{t('managementFailoverTitle')}</p><p className="mt-1 text-xs leading-relaxed text-muted-foreground">{t(working.server.routing_policy === 'fastest' ? 'managementRoutingFastestHint' : working.server.routing_policy === 'cheapest' ? 'managementRoutingCheapestHint' : working.server.routing_policy === 'round_robin' ? 'managementRoutingRoundRobinHint' : 'routeHint')}</p></div>
      </div>

      {working.server.session_affinity_sec > 0 ? <p className="text-xs text-muted-foreground">{t('managementAffinityHint', { seconds: working.server.session_affinity_sec })}</p> : null}
      <div className="relative w-full sm:max-w-sm">
        <Search aria-hidden className="pointer-events-none absolute top-1/2 left-3 size-4 -translate-y-1/2 text-muted-foreground" />
        <Input value={query} onChange={(event) => setQuery(event.target.value)} placeholder={t('managementSearchRoutes')} aria-label={t('managementSearchRoutes')} className="h-10 bg-card pl-9" />
      </div>

      {visible.length ? (
        <div className="space-y-4">
          {visible.map(({ route, index }) => (
            <article key={`${route.model}-${index}`} className="overflow-hidden rounded-2xl border bg-card">
              <div className="flex flex-wrap items-center gap-3 border-b px-4 py-4 sm:px-5">
                <div className="flex size-10 shrink-0 items-center justify-center rounded-xl bg-primary/10 text-primary"><GitBranch className="size-5" /></div>
                <div className="min-w-0 flex-1">
                  <div className="flex flex-wrap items-center gap-2">
                    <h2 className="truncate font-mono text-sm font-semibold">{route.model || '—'}</h2>
                    {route.model.includes('*') ? <Badge variant="outline" className="rounded-md text-[10px]">{t('managementWildcard')}</Badge> : null}
                    {route.policy ? <Badge variant="secondary" className="rounded-md font-mono text-[10px]">{route.policy}</Badge> : null}
                  </div>
                  <p className="mt-1 text-xs text-muted-foreground">{t('managementTargetCount', { n: (route.targets ?? []).length })}</p>
                </div>
                <Switch aria-label={t('managementToggleRoute', { model: route.model })} checked={route.enabled} onCheckedChange={(enabled) => update((draft) => { const target = draft.routes[index]; if (target) target.enabled = enabled })} />
                <div className="flex items-center gap-1">
                  <Button size="icon" variant="ghost" title={t('edit')} aria-label={t('managementEditRoute', { model: route.model })} onClick={() => setEditing({ index, draft: route, isNew: false })}><Pencil className="size-4" /></Button>
                  <Button size="icon" variant="ghost" title={t('remove')} aria-label={t('managementRemoveRoute', { model: route.model })} className="text-muted-foreground hover:bg-destructive/10 hover:text-destructive" onClick={() => {
                    if (!window.confirm(t('confirmDeleteRoute', { model: route.model }))) return
                    update((draft) => { draft.routes.splice(index, 1) })
                  }}><Trash2 className="size-4" /></Button>
                </div>
              </div>
              <ol className="flex flex-col gap-3 p-4 sm:flex-row sm:flex-wrap sm:items-stretch sm:p-5" aria-label={t('colTargets')}>
                {(route.targets ?? []).map((target, at) => {
                  const isGroup = !!target.group && !target.provider && !target.route
                  const isRoute = !!target.route && !target.provider && !target.group
                  const provider = !isGroup && !isRoute && target.provider ? known.get(target.provider) : undefined
                  const groupMembers = isGroup ? providers.filter((item) => (item.groups ?? []).includes(target.group!)) : []
                  const groupEnabled = groupMembers.filter((item) => item.enabled)
                  const refRoute = isRoute
                    ? (routes.find((item) => item.model === target.route) ?? routes.find((item) => item.enabled && matchModelPattern(item.model, target.route!)))
                    : undefined
                  const missing = isGroup ? !groupMembers.length : isRoute ? !refRoute : !provider
                  const disabled = isGroup ? (groupMembers.length > 0 && !groupEnabled.length) : isRoute ? (!!refRoute && !refRoute.enabled) : (!!provider && !provider.enabled)
                  const title = isGroup ? `@${target.group}` : isRoute ? `route:${target.route}` : (target.provider || '—')
                  const upstreamModel = target.model || (isRoute ? (refRoute?.model || target.route) : route.model)
                  return (
                    <li key={at} className="flex min-w-0 flex-col items-stretch gap-3 sm:flex-row sm:items-center">
                      {at > 0 ? <><ArrowDown aria-hidden className="ml-4 size-4 text-muted-foreground/60 sm:hidden" /><ArrowRight aria-hidden className="hidden size-4 shrink-0 text-muted-foreground/60 sm:block" /></> : null}
                      <div className={cn('flex min-w-0 items-start gap-3 rounded-xl border p-3 sm:w-64', at === 0 ? 'border-primary/25 bg-primary/4' : 'bg-muted/30', missing && 'border-destructive/30')}>
                        <span className={cn('flex size-7 shrink-0 items-center justify-center rounded-lg text-xs font-semibold tabular-nums', at === 0 ? 'bg-primary text-primary-foreground' : 'bg-muted text-muted-foreground')}>{at + 1}</span>
                        <div className="min-w-0 flex-1">
                          <div className="mb-1 flex flex-wrap items-center gap-1.5">
                            <p className="text-[10px] font-medium tracking-wide text-muted-foreground">{t(at === 0 ? 'managementPrimary' : 'managementFallback')}</p>
                            {isGroup ? <Badge variant="secondary" className="rounded px-1.5 py-0 text-[10px]">{t('managementTargetKindGroup')}</Badge> : null}
                            {isRoute ? <Badge variant="outline" className="rounded px-1.5 py-0 text-[10px]">{t('managementTargetKindRoute')}</Badge> : null}
                            {target.policy ? <Badge variant="outline" className="rounded px-1.5 py-0 font-mono text-[10px]">{target.policy}</Badge> : null}
                          </div>
                          <p title={title} className={cn('truncate font-mono text-xs font-medium', missing && 'text-destructive')}>{title}</p>
                          <p title={upstreamModel} className="mt-1.5 truncate font-mono text-[11px] text-muted-foreground">{upstreamModel}</p>
                          {isGroup && !missing ? <p className="mt-1 text-[11px] text-muted-foreground">{t('managementGroupMembers', { n: groupMembers.length, enabled: groupEnabled.length })}</p> : null}
                          {missing ? <p className="mt-1.5 text-[11px] text-destructive">{t(isGroup ? 'managementMissingGroup' : isRoute ? 'managementMissingRouteTarget' : 'managementMissingProvider')}</p> : disabled ? <p className="mt-1.5 text-[11px] text-warn">{t(isGroup ? 'managementGroupDisabled' : isRoute ? 'managementRouteTargetDisabled' : 'managementDisabled')}</p> : null}
                        </div>
                      </div>
                    </li>
                  )
                })}
                {!(route.targets ?? []).length ? <li className="text-sm text-muted-foreground">{t('managementNoTargets')}</li> : null}
              </ol>
              {!route.enabled ? <div className="border-t px-5 py-2.5 text-xs text-muted-foreground">{t(working.server.pass_through_unknown ? 'managementDisabledRouteFallback' : 'managementRouteDisabled')}</div> : null}
            </article>
          ))}
        </div>
      ) : (
        <div className="flex flex-col items-center rounded-2xl border border-dashed bg-card px-6 py-16 text-center">
          <div className="mb-5 rounded-2xl bg-primary/8 p-4 text-primary"><GitBranch className="size-7" /></div>
          <h2 className="text-lg font-semibold">{t(routes.length ? 'managementNoMatches' : 'managementEmptyRoutes')}</h2>
          <p className="mt-2 max-w-sm text-sm leading-relaxed text-muted-foreground">{t(routes.length ? 'managementNoMatchesHint' : 'managementEmptyRoutesHint')}</p>
          <Button className="mt-6" variant={routes.length ? 'outline' : 'default'} onClick={() => { if (routes.length) setQuery(''); else addRoute() }}>{routes.length ? t('managementResetFilters') : <><Plus className="size-4" />{t('newRoute')}</>}</Button>
        </div>
      )}

      {autoMapping ? <AutoMappingDialog onClose={() => setAutoMapping(false)} /> : null}
      {editing ? <RouteDialog key={`${editing.index}-${editing.isNew}`} open draft={editing.draft} isNew={editing.isNew} onCancel={() => setEditing(null)} onApply={(route) => {
        if (!editing.isNew && JSON.stringify(working.routes[editing.index]) !== JSON.stringify(editing.draft)) {
          toast.error(t('managementEditorConflict'))
          return
        }
        update((draft) => { if (editing.isNew) draft.routes.push(route); else draft.routes[editing.index] = route })
        setEditing(null)
      }} /> : null}
    </div>
  )
}
