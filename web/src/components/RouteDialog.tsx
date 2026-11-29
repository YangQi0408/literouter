import { ArrowDown, ArrowUp, GitBranch, Plus, ShieldCheck, Trash2 } from 'lucide-react'
import { useEffect, useId, useState } from 'react'

import { Field, SwitchField, TextField } from '@/components/fields'
import { Button } from '@/components/ui/button'
import { Input } from '@/components/ui/input'
import {
  Dialog,
  DialogContent,
  DialogDescription,
  DialogFooter,
  DialogHeader,
  DialogTitle,
} from '@/components/ui/dialog'
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from '@/components/ui/select'
import type { RouteConfig, RouteTarget } from '@/lib/api'
import { useI18n } from '@/lib/i18n'
import { allGroupNames, routeIssue } from '@/lib/provider-route-edit'
import { cn } from '@/lib/utils'
import { useStore } from '@/store'

const INHERIT_POLICY = '__inherit__'
const POLICIES = ['priority', 'round_robin', 'fastest', 'cheapest'] as const
type TargetKind = 'provider' | 'group' | 'route'

const targetKindOf = (target: RouteTarget): TargetKind => {
  if (target.group !== undefined && !target.provider && !target.route) return 'group'
  if (target.route !== undefined && !target.provider && !target.group) return 'route'
  return 'provider'
}

export const blankRoute = (): RouteConfig => ({
  model: '',
  targets: [{ provider: '', model: '' }],
  enabled: true,
  policy: '',
})

export function RouteDialog({
  open,
  draft,
  isNew,
  onCancel,
  onApply,
}: {
  open: boolean
  draft: RouteConfig
  isNew: boolean
  onCancel: () => void
  onApply: (route: RouteConfig) => void
}) {
  const { t } = useI18n()
  const { working, loaded } = useStore()
  const [route, setRoute] = useState<RouteConfig>(draft)
  const fieldId = useId()

  useEffect(() => {
    if (open) setRoute(draft)
  }, [open, draft])

  const allProviders = working?.providers ?? []
  const providers = allProviders.map((provider) => provider.id).filter(Boolean)
  const groups = allGroupNames(allProviders)
  const otherRoutes = (working?.routes ?? []).filter((item) => isNew || item.model !== draft.model)
  const targets = route.targets ?? []
  const issue = routeIssue(route, otherRoutes.map((item) => item.model), providers, groups, otherRoutes)
  const edited = JSON.stringify(route) !== JSON.stringify(draft)
  const cancel = () => { if (!edited || window.confirm(t('managementDiscardDialog'))) onCancel() }
  useEffect(() => {
    if (!edited) return
    const beforeUnload = (event: BeforeUnloadEvent) => { event.preventDefault(); event.returnValue = '' }
    window.addEventListener('beforeunload', beforeUnload)
    return () => window.removeEventListener('beforeunload', beforeUnload)
  }, [edited])

  const replaceTarget = (index: number, nextTarget: RouteTarget) =>
    setRoute((prev) => ({
      ...prev,
      targets: (prev.targets ?? []).map((target, at) => (at === index ? nextTarget : target)),
    }))

  const switchKind = (index: number, kind: TargetKind) => {
    const existing = targets[index] ?? {}
    const base: RouteTarget = {
      ...(existing.model ? { model: existing.model } : {}),
      ...(existing.policy ? { policy: existing.policy } : {}),
    }
    if (kind === 'group') replaceTarget(index, { ...base, group: existing.group ?? groups[0] ?? '' })
    else if (kind === 'route') replaceTarget(index, { ...base, route: existing.route ?? otherRoutes[0]?.model ?? '' })
    else replaceTarget(index, { ...base, provider: existing.provider ?? providers[0] ?? '' })
  }

  const policyLabel = (policy: string, inheritKey: string) =>
    policy === 'priority' ? t('managementPolicyPriority')
    : policy === 'round_robin' ? t('managementPolicyRoundRobin')
    : policy === 'fastest' ? t('managementPolicyFastest')
    : policy === 'cheapest' ? t('managementPolicyCheapest')
    : policy || t(inheritKey)

  const policies = (selected?: string) => [...new Set([...POLICIES, ...(loaded?.plugin_strategies ?? []), ...(selected ? [selected] : [])])]

  const move = (index: number, delta: number) =>
    setRoute((prev) => {
      const next = [...(prev.targets ?? [])]
      const target = next[index]
      const destination = index + delta
      if (!target || destination < 0 || destination >= next.length) return prev
      next.splice(index, 1)
      next.splice(destination, 0, target)
      return { ...prev, targets: next }
    })

  return (
    <Dialog open={open} onOpenChange={(next) => (next ? undefined : cancel())}>
      <DialogContent className="flex max-h-[calc(100dvh-2rem)] flex-col gap-0 overflow-hidden p-0 sm:max-w-2xl">
        <DialogHeader className="border-b px-5 py-5 text-left sm:px-6">
          <div className="flex items-center gap-3 pr-6">
            <div className="flex size-11 shrink-0 items-center justify-center rounded-xl bg-primary/10 text-primary"><GitBranch className="size-5" /></div>
            <div className="min-w-0"><DialogTitle>{isNew ? t('newRoute') : t('editRoute')}</DialogTitle><DialogDescription className="mt-1.5 text-xs leading-relaxed">{t('managementRouteDialogHint')}</DialogDescription></div>
          </div>
        </DialogHeader>

        <div className="max-h-[65dvh] min-h-0 space-y-6 overflow-y-auto overscroll-contain px-5 py-6 sm:px-6">
          <div className="grid gap-5 sm:grid-cols-2">
            <Field label={t('managementPublicModel')} hint={t('managementPublicModelHint')}>
              <TextField value={route.model} placeholder="gpt-4o or claude-*" onChange={(model) => setRoute((prev) => ({ ...prev, model }))} />
            </Field>
            <Field label={t('managementAvailability')}>
              <SwitchField checked={route.enabled} onChange={(enabled) => setRoute((prev) => ({ ...prev, enabled }))} label={t('managementEnabled')} />
            </Field>
            <Field label={t('managementRoutePolicy')} hint={t('managementRoutePolicyHint')} wide>
              <Select value={route.policy || INHERIT_POLICY} onValueChange={(value) => setRoute((prev) => ({ ...prev, policy: value === INHERIT_POLICY ? '' : value }))}>
                <SelectTrigger aria-label={t('managementRoutePolicy')} className="h-10 w-full font-mono text-sm"><SelectValue /></SelectTrigger>
                <SelectContent>
                  <SelectItem value={INHERIT_POLICY}>{t('managementPolicyInheritServer')} ({working?.server.routing_policy ?? 'priority'})</SelectItem>
                  {policies(route.policy).map((policy) => <SelectItem key={policy} value={policy} className="font-mono text-sm">{policyLabel(policy, 'managementPolicyInheritServer')}</SelectItem>)}
                </SelectContent>
              </Select>
            </Field>
          </div>

          <section className="border-t pt-5">
            <div className="mb-4">
              <h3 className="text-sm font-semibold">{t('managementFailoverTitle')}</h3>
              <p className="mt-1 text-xs leading-relaxed text-muted-foreground">{t(working?.server.routing_policy === 'fastest' ? 'managementRoutingFastestHint' : working?.server.routing_policy === 'cheapest' ? 'managementRoutingCheapestHint' : working?.server.routing_policy === 'round_robin' ? 'managementRoutingRoundRobinHint' : 'routeHint')}</p>
            </div>
            {(working?.server.session_affinity_sec ?? 0) > 0 ? <p className="mb-4 text-xs text-muted-foreground">{t('managementAffinityHint', { seconds: working!.server.session_affinity_sec })}</p> : null}
            {!providers.length ? <p className="mb-4 rounded-xl border border-warn/20 bg-warn/5 px-3 py-2.5 text-xs leading-relaxed text-warn">{t('managementAddProviderFirst')}</p> : null}
            <div className="space-y-3">
              {targets.map((target, index) => {
                const kind = targetKindOf(target)
                const groupMembers = kind === 'group' && target.group
                  ? allProviders.filter((provider) => (provider.groups ?? []).includes(target.group!))
                  : []
                const modelSuggestions = kind === 'group'
                  ? [...new Set(groupMembers.flatMap((provider) => provider.models ?? []))]
                  : kind === 'provider'
                    ? [...new Set(allProviders.find((provider) => provider.id === target.provider)?.models ?? [])]
                    : []
                return (
                <div key={index} className={cn('overflow-hidden rounded-xl border', index === 0 && 'border-primary/25')}>
                  <div className={cn('flex items-center gap-2 border-b px-3 py-2', index === 0 ? 'bg-primary/5' : 'bg-muted/40')}>
                    <span className={cn('flex size-6 items-center justify-center rounded-md text-[11px] font-semibold tabular-nums', index === 0 ? 'bg-primary text-primary-foreground' : 'bg-muted text-muted-foreground')}>{index + 1}</span>
                    <span className="text-xs font-medium">{t(index === 0 ? 'managementPrimary' : 'managementFallback')}</span>
                    <div className="ml-auto flex items-center gap-0.5">
                      <Button type="button" size="icon" variant="ghost" className="size-8" title={t('moveUp')} aria-label={t('managementMoveTargetUp', { n: index + 1 })} disabled={index === 0} onClick={() => move(index, -1)}><ArrowUp className="size-3.5" /></Button>
                      <Button type="button" size="icon" variant="ghost" className="size-8" title={t('moveDown')} aria-label={t('managementMoveTargetDown', { n: index + 1 })} disabled={index === targets.length - 1} onClick={() => move(index, 1)}><ArrowDown className="size-3.5" /></Button>
                      <Button type="button" size="icon" variant="ghost" className="size-8 text-muted-foreground hover:text-destructive" title={t('remove')} aria-label={t('managementRemoveTarget', { n: index + 1 })} disabled={targets.length === 1} onClick={() => setRoute((prev) => ({ ...prev, targets: (prev.targets ?? []).filter((_, at) => at !== index) }))}><Trash2 className="size-3.5" /></Button>
                    </div>
                  </div>
                  <div className="grid gap-4 p-4 sm:grid-cols-2">
                    <Field label={t('managementTargetType')}>
                      <Select value={kind} onValueChange={(value) => switchKind(index, value as TargetKind)}>
                        <SelectTrigger aria-label={t('managementTargetKindLabel', { n: index + 1 })} className="h-10 w-full text-sm"><SelectValue /></SelectTrigger>
                        <SelectContent>
                          <SelectItem value="provider">{t('managementTargetKindProvider')}</SelectItem>
                          <SelectItem value="group">{t('managementTargetKindGroup')}</SelectItem>
                          <SelectItem value="route">{t('managementTargetKindRoute')}</SelectItem>
                        </SelectContent>
                      </Select>
                    </Field>
                    {kind === 'provider' ? (
                      <Field label={t('colProvider')}>
                        <Select value={target.provider || undefined} onValueChange={(provider) => replaceTarget(index, { ...target, provider })}>
                          <SelectTrigger aria-label={t('managementTargetProviderLabel', { n: index + 1 })} className="h-10 w-full min-w-0 font-mono text-sm"><SelectValue placeholder={t('managementSelectProvider')} /></SelectTrigger>
                          <SelectContent>
                            {providers.map((id) => <SelectItem key={id} value={id} className="font-mono text-sm">{id}{allProviders.find((provider) => provider.id === id)?.enabled === false ? ` · ${t('managementDisabled')}` : ''}</SelectItem>)}
                            {target.provider && !providers.includes(target.provider) ? <SelectItem value={target.provider} className="font-mono text-sm">{target.provider} · {t('managementMissingProvider')}</SelectItem> : null}
                          </SelectContent>
                        </Select>
                      </Field>
                    ) : kind === 'group' ? (
                      <Field label={t('managementTargetGroup')} hint={target.group ? t('managementGroupMembers', { n: groupMembers.length, enabled: groupMembers.filter((m) => m.enabled).length }) : undefined}>
                        <Select value={target.group || undefined} onValueChange={(group) => replaceTarget(index, { ...target, group })}>
                          <SelectTrigger aria-label={t('managementTargetGroupLabel', { n: index + 1 })} className="h-10 w-full min-w-0 font-mono text-sm"><SelectValue placeholder={t('managementSelectGroup')} /></SelectTrigger>
                          <SelectContent>
                            {groups.map((group) => {
                              const count = allProviders.filter((p) => (p.groups ?? []).includes(group)).length
                              return <SelectItem key={group} value={group} className="font-mono text-sm">@{group} ({count})</SelectItem>
                            })}
                            {target.group && !groups.includes(target.group) ? <SelectItem value={target.group} className="font-mono text-sm">@{target.group} · {t('managementMissingGroup')}</SelectItem> : null}
                          </SelectContent>
                        </Select>
                      </Field>
                    ) : (
                      <Field label={t('managementTargetRoute')}>
                        <Select value={target.route || undefined} onValueChange={(refRoute) => replaceTarget(index, { ...target, route: refRoute })}>
                          <SelectTrigger aria-label={t('managementTargetRouteLabel', { n: index + 1 })} className="h-10 w-full min-w-0 font-mono text-sm"><SelectValue placeholder={t('managementSelectRoute')} /></SelectTrigger>
                          <SelectContent>
                            {otherRoutes.map((item) => <SelectItem key={item.model} value={item.model} className="font-mono text-sm">{item.model}{item.enabled === false ? ` · ${t('managementDisabled')}` : ''}</SelectItem>)}
                            {target.route && !otherRoutes.some((item) => item.model === target.route) ? <SelectItem value={target.route} className="font-mono text-sm">{target.route} · {t('managementMissingRouteTarget')}</SelectItem> : null}
                          </SelectContent>
                        </Select>
                      </Field>
                    )}
                    <Field label={t('managementUpstreamModel')}>
                      <Input
                        value={target.model ?? ''}
                        list={`${fieldId}-models-${index}`}
                        placeholder={kind === 'route' ? t('managementFollowTargetRoute') : route.model.includes('*') ? t('managementKeepModelWildcard') : (route.model || t('managementKeepModel'))}
                        aria-label={t('managementTargetModelLabel', { n: index + 1 })}
                        onChange={(event) => replaceTarget(index, { ...target, model: event.target.value })}
                        className="h-10 font-mono text-sm"
                      />
                      <datalist id={`${fieldId}-models-${index}`}>{modelSuggestions.map((model) => <option key={model} value={model} />)}</datalist>
                    </Field>
                    <Field label={t('managementTargetPolicy')}>
                      <Select value={target.policy || INHERIT_POLICY} onValueChange={(value) => replaceTarget(index, { ...target, policy: value === INHERIT_POLICY ? '' : value })}>
                        <SelectTrigger aria-label={t('managementTargetPolicyLabel', { n: index + 1 })} className="h-10 w-full font-mono text-sm"><SelectValue /></SelectTrigger>
                        <SelectContent>
                          <SelectItem value={INHERIT_POLICY}>{t('managementPolicyInheritRoute')} ({route.policy || working?.server.routing_policy || 'priority'})</SelectItem>
                          {policies(target.policy).map((policy) => <SelectItem key={policy} value={policy} className="font-mono text-sm">{policyLabel(policy, 'managementPolicyInheritRoute')}</SelectItem>)}
                        </SelectContent>
                      </Select>
                    </Field>
                  </div>
                </div>
                )
              })}
              <Button type="button" variant="outline" className="h-10 w-full border-dashed bg-muted/10" onClick={() => setRoute((prev) => ({ ...prev, targets: [...(prev.targets ?? []), groups.length ? { group: groups[0], model: '' } : { provider: '', model: '' }] }))}><Plus className="size-4" />{t('addTarget')}</Button>
            </div>
          </section>
        </div>

        {issue ? <p role="alert" className="border-t px-5 py-3 text-xs text-destructive sm:px-6">{t(issue.key, issue.values)}</p> : null}
        <DialogFooter className="border-t bg-muted/20 p-4 sm:items-center sm:px-6">
          <p className="mr-auto hidden items-center gap-1.5 text-xs text-muted-foreground sm:flex"><ShieldCheck className="size-3.5" />{t('managementDraftHint')}</p>
          <Button variant="outline" onClick={cancel}>{t('cancel')}</Button>
          <Button disabled={!!issue} onClick={() => onApply({
            ...route,
            model: route.model.trim(),
            policy: route.policy?.trim() ?? '',
            targets: targets.map((target) => {
              const kind = targetKindOf(target)
              const model = target.model?.trim()
              const policy = target.policy?.trim()
              return {
                ...(kind === 'group'
                  ? { group: target.group?.trim() ?? '' }
                  : kind === 'route'
                    ? { route: target.route?.trim() ?? '' }
                    : { provider: target.provider?.trim() ?? '' }),
                ...(model ? { model } : {}),
                ...(policy ? { policy } : {}),
              }
            }),
          })}>{t('apply')}</Button>
        </DialogFooter>
      </DialogContent>
    </Dialog>
  )
}
