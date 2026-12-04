import { ScanEye } from 'lucide-react'
import { useEffect, useRef, useState } from 'react'
import { Button } from '@/components/ui/button'
import { Input } from '@/components/ui/input'
import { useI18n } from '@/lib/i18n'
import PreviewWorker from '@/lib/model-map.worker?worker&inline'

export function ModelMapPreview({ draft }: { draft: () => Record<string, unknown> }) {
  const { t } = useI18n()
  const [name, setName] = useState('')
  const [result, setResult] = useState<{ name?: string; error?: boolean } | null>(null)
  const stop = useRef<() => void>(() => {})
  useEffect(() => () => stop.current(), [])
  useEffect(() => { stop.current(); setResult(null) }, [draft])
  function preview() {
    stop.current()
    setResult(null)
    try {
      const options = draft()
      const worker = new PreviewWorker()
      const fail = () => { stop.current(); setResult({ error: true }) }
      const timer = window.setTimeout(fail, 1000)
      stop.current = () => { window.clearTimeout(timer); worker.terminate() }
      worker.onerror = fail
      worker.onmessage = ({ data }) => { stop.current(); setResult(data) }
      worker.postMessage({ name, options })
    } catch { stop.current(); setResult({ error: true }) }
  }
  return <div className="space-y-2 border-t pt-3">
    <div className="flex items-center gap-2"><Input value={name} maxLength={512} placeholder={t('pluginPreviewModel')} aria-label={t('pluginPreviewModel')} onChange={e => { stop.current(); setName(e.target.value); setResult(null) }} />
      <Button type="button" size="sm" variant="outline" disabled={!name} onClick={preview}><ScanEye className="size-4" />{t('pluginPreview')}</Button></div>
    {result && <output className="block break-all text-sm">{result.error ? t('pluginPreviewFailed') : result.name}</output>}
  </div>
}
