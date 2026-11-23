import * as Popover from '@radix-ui/react-popover'
import { Copy, X } from 'lucide-react'
import { useEffect, useId, useRef, useState, type ReactNode } from 'react'
import { toast } from 'sonner'

import { Button } from '@/components/ui/button'
import { exactTokenCount, humanTokens } from '@/lib/format'
import { useI18n } from '@/lib/i18n'
import { cn } from '@/lib/utils'

type Mode = 'closed' | 'preview' | 'pinned'

/** One accessible trigger for compact counts, including counts inside dialogs.
 * Hover/focus previews never steal focus; clicking pins the interactive panel. */
export function TokenCount({ prompt = 0, completion = 0, display = 'total', children, className }: {
  prompt?: number
  completion?: number
  display?: 'total' | 'prompt' | 'completion'
  children?: ReactNode
  className?: string
}) {
  const { t } = useI18n()
  const [mode, setMode] = useState<Mode>('closed')
  const current = useRef<Mode>('closed')
  const timer = useRef<ReturnType<typeof setTimeout> | undefined>(undefined)
  const trigger = useRef<HTMLButtonElement>(null)
  const panel = useRef<HTMLDivElement>(null)
  const suppressFocus = useRef(false)
  const id = useId()
  const total = prompt + completion
  const value = display === 'prompt' ? prompt : display === 'completion' ? completion : total
  const rows = [
    { key: 'tokenExactTotal', value: total },
    { key: 'tokenExactPrompt', value: prompt },
    { key: 'tokenExactCompletion', value: completion },
  ]

  useEffect(() => () => clearTimeout(timer.current), [])

  function change(next: Mode) {
    clearTimeout(timer.current)
    current.current = next
    setMode(next)
  }

  function preview() {
    clearTimeout(timer.current)
    if (current.current === 'closed' && !suppressFocus.current) change('preview')
  }

  function leave() {
    clearTimeout(timer.current)
    timer.current = setTimeout(() => {
      if (current.current !== 'pinned' && document.activeElement !== trigger.current &&
          !panel.current?.contains(document.activeElement)) change('closed')
    }, 180)
  }

  function dismiss(restoreFocus = false) {
    change('closed')
    if (restoreFocus) {
      suppressFocus.current = true
      trigger.current?.focus({ preventScroll: true })
      suppressFocus.current = false
    }
  }

  function focusPanel() {
    change('pinned')
    requestAnimationFrame(() => panel.current?.querySelector<HTMLButtonElement>('button')?.focus())
  }

  async function copy(count: number) {
    change('pinned')
    try {
      await navigator.clipboard.writeText(String(count))
      toast.success(t('copied'))
    } catch {
      toast.error(t('clipboardFailed'))
    }
  }

  return (
    <Popover.Root open={mode !== 'closed'} onOpenChange={(open) => { if (!open) dismiss() }}>
      <Popover.Anchor asChild>
        <button ref={trigger} type="button" data-token-count="" aria-haspopup="dialog"
          aria-expanded={mode !== 'closed'} aria-controls={mode !== 'closed' ? id : undefined}
          aria-label={t('tokenExactShow', { value: humanTokens(value) })}
          className={cn('cursor-pointer rounded-sm text-inherit underline decoration-dotted decoration-current/35 underline-offset-4 hover:decoration-current focus-visible:outline-2 focus-visible:outline-offset-4 focus-visible:outline-ring', className)}
          onPointerEnter={(event) => { if (event.pointerType === 'mouse') preview() }}
          onPointerLeave={leave}
          onFocus={() => { if (trigger.current?.matches(':focus-visible')) preview() }}
          onBlur={leave}
          onClick={(event) => {
            event.stopPropagation()
            if (current.current === 'pinned') dismiss()
            else if (event.detail === 0) focusPanel()
            else change('pinned')
          }}
          onKeyDown={(event) => {
            if (event.key === 'ArrowDown' || (event.key === 'Tab' && !event.shiftKey && current.current !== 'closed')) {
              event.preventDefault()
              focusPanel()
            } else if (event.key === 'Escape' && current.current !== 'closed') {
              event.stopPropagation()
              dismiss()
            }
          }}>
          {children ?? humanTokens(value)}
        </button>
      </Popover.Anchor>
      <Popover.Portal>
        <Popover.Content ref={panel} id={id} data-token-details="" data-pinned={mode === 'pinned'}
          side="bottom" align="start" sideOffset={8} collisionPadding={12}
          aria-labelledby={`${id}-title`} aria-describedby={`${id}-hint`}
          className="z-[60] w-[340px] max-w-[calc(100vw-24px)] rounded-xl border bg-popover p-4 text-sm text-popover-foreground shadow-xl outline-none"
          onOpenAutoFocus={(event) => event.preventDefault()}
          onCloseAutoFocus={(event) => event.preventDefault()}
          onPointerEnter={() => clearTimeout(timer.current)} onPointerLeave={leave}
          onFocusCapture={() => clearTimeout(timer.current)} onBlurCapture={leave}
          onEscapeKeyDown={(event) => {
            event.stopPropagation()
            event.preventDefault()
            dismiss(Boolean(panel.current?.contains(document.activeElement)))
          }}
          onInteractOutside={(event) => {
            if (trigger.current?.contains(event.target as Node)) event.preventDefault()
          }}>
          <div className="mb-3 flex items-center justify-between gap-3">
            <h3 id={`${id}-title`} className="text-sm font-semibold">{t('tokenExactTitle')}</h3>
            <Button size="icon" variant="ghost" className="size-7" aria-label={t('close')} onClick={() => dismiss(true)}><X className="size-4" aria-hidden="true" /></Button>
          </div>
          <dl className="space-y-2">
            {rows.map((row) => {
              const exact = exactTokenCount(row.value)
              return <div key={row.key} className="grid grid-cols-[minmax(0,1fr)_auto_auto] items-center gap-2">
                <dt className="text-xs text-muted-foreground">{t(row.key)}</dt>
                <dd className="select-text whitespace-nowrap font-mono text-xs font-medium tnum">{exact ?? humanTokens(row.value)}</dd>
                <Button size="icon" variant="ghost" className="size-8" disabled={exact === null}
                  aria-label={t('tokenExactCopy', { label: t(row.key) })} title={t('tokenExactCopy', { label: t(row.key) })}
                  onClick={() => void copy(row.value)}><Copy className="size-3.5" aria-hidden="true" /></Button>
              </div>
            })}
          </dl>
          <p id={`${id}-hint`} className="mt-3 border-t pt-3 text-[11px] leading-relaxed text-muted-foreground">
            {t(rows.some((row) => exactTokenCount(row.value) === null) ? 'tokenExactUnavailable' : 'tokenExactHint')}
          </p>
        </Popover.Content>
      </Popover.Portal>
    </Popover.Root>
  )
}
