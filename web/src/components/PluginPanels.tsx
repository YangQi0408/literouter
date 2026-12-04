import { Puzzle, Settings2 } from 'lucide-react'
import { useState } from 'react'
import { toast } from 'sonner'

import { PluginOptions } from '@/components/PluginOptions'
import { PluginActions } from '@/components/PluginActions'
import { Button } from '@/components/ui/button'
import { Dialog, DialogContent, DialogDescription, DialogHeader, DialogTitle } from '@/components/ui/dialog'
import { api, type PluginInfo, type PluginPanel } from '@/lib/api'
import { useI18n } from '@/lib/i18n'
import { pluginLabel } from '@/lib/plugin-options'
import { useStore } from '@/store'

export function PluginPanels({ slot }: { slot: PluginPanel['slot'] }) {
  const { t, lang } = useI18n()
  const { loaded, refresh } = useStore()
  const [plugin, setPlugin] = useState<PluginInfo | null>(null)
  const [busy, setBusy] = useState(false)
  const panels = loaded?.plugin_panels?.filter((panel) => panel.slot === slot) ?? []
  if (!panels.length) return null

  async function open(id: string) {
    setBusy(true)
    try {
      const { plugins } = await api.plugins()
      const current = plugins.find((entry) => entry.id === id && entry.enabled && !entry.error && entry.ui)
      if (current) setPlugin(current)
      else {
        toast.error(t('pluginPanelUnavailable'))
        await refresh()
      }
    } catch (err) { toast.error(err instanceof Error ? t(err.message) : String(err)) }
    finally { setBusy(false) }
  }

  return <section aria-label={t('pluginPanels')} className="divide-y border-y">
    {panels.map((panel) => <div key={panel.id} className="flex items-center justify-between gap-3 py-2.5">
      <div className="flex min-w-0 items-center gap-2 text-sm font-medium">
        <Puzzle className="size-4 shrink-0 text-muted-foreground" /><span className="break-words">{pluginLabel(panel.title, lang)}</span>
      </div>
      <Button variant="ghost" size="icon" className="shrink-0" title={t('pluginOptions')}
        aria-label={`${t('pluginOptions')}: ${panel.id}`} disabled={busy} onClick={() => void open(panel.id)}><Settings2 className="size-4" /></Button>
    </div>)}
    <Dialog open={plugin !== null} onOpenChange={(open) => { if (!open) setPlugin(null) }}>
      <DialogContent className="max-h-[85dvh] overflow-y-auto">
        <DialogHeader>
          <DialogTitle>{plugin?.ui ? pluginLabel(plugin.ui.title, lang) : t('pluginOptions')}</DialogTitle>
          <DialogDescription>{plugin?.id}</DialogDescription>
        </DialogHeader>
        {plugin && <PluginActions key={`${plugin.id}-actions`} plugin={plugin} />}
        {plugin && <PluginOptions key={plugin.id} plugin={plugin} onSave={async (options) => {
          await api.setPlugin(plugin.id, { options })
          setPlugin(null)
          await refresh()
          toast.success(t('pluginOptionsSaved'))
        }} />}
      </DialogContent>
    </Dialog>
  </section>
}
