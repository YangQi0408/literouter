/** The same compact formatting the C++ front ends use, so a number reads the
 *  same in the console as it does in `literouter status`. */

export function humanCount(value: number): string {
  const n = Number(value || 0)
  if (n < 1000) return String(n)
  if (n < 1e6) return `${(n / 1e3).toFixed(n < 1e4 ? 1 : 0)}k`
  if (n < 1e9) return `${(n / 1e6).toFixed(n < 1e7 ? 1 : 0)}M`
  return `${(n / 1e9).toFixed(1)}G`
}

/** Decimal token counts: B means billion. Keep units, band promotion and
 *  positive ties rounding up in sync with the C++ humanTokens(). */
export function humanTokens(value: number): string {
  const n = Number(value || 0)
  if (n < 1000) return String(n)
  const units = ['K', 'M', 'B', 'T']
  let scaled = n
  let divisions = 0
  do {
    scaled /= 1000
    divisions += 1
  } while (scaled >= 999.5 && divisions < units.length)
  const unit = units[divisions - 1]
  return scaled < 10
    ? `${(Math.round(scaled * 10) / 10).toFixed(1)}${unit}`
    : `${Math.round(scaled).toFixed(0)}${unit}`
}

/** Never claim exactness after JSON numbers have exceeded JS integer precision. */
export function exactTokenCount(value: number): string | null {
  if (!Number.isSafeInteger(value) || value < 0) return null
  return value.toLocaleString('en-US', { maximumFractionDigits: 0 })
}

export function humanBytes(value: number): string {
  const n = Number(value || 0)
  if (n < 1024) return `${n} B`
  if (n < 1024 ** 2) return `${(n / 1024).toFixed(1)} KB`
  if (n < 1024 ** 3) return `${(n / 1024 ** 2).toFixed(1)} MB`
  return `${(n / 1024 ** 3).toFixed(2)} GB`
}

export function humanMillis(ms: number): string {
  const n = Number(ms || 0)
  if (n < 1000) return `${n.toFixed(n < 10 ? 1 : 0)}ms`
  return `${(n / 1000).toFixed(1)}s`
}

export function humanDuration(seconds: number): string {
  // "—" for a nonsense input, as the C++ side does: printing "0s" would make a
  // value that is not a measurement look like one.
  if (seconds < 0) return '—'
  const s = Math.max(0, Math.floor(Number(seconds) || 0))
  const d = Math.floor(s / 86400)
  const h = Math.floor((s % 86400) / 3600)
  const m = Math.floor((s % 3600) / 60)
  const r = s % 60
  if (d) return `${d}d ${h}h`
  if (h) return `${h}h ${m}m`
  if (m) return `${m}m ${r}s`
  return `${r}s`
}

/** Like humanDuration, but it never drops the seconds.
 *
 *  The uptime tile repaints every second, and a formatter that coarsens to
 *  minutes past the first hour would leave a running server looking stopped. */
export function humanUptime(seconds: number): string {
  if (seconds < 0) return '—'
  const s = Math.max(0, Math.floor(Number(seconds) || 0))
  const d = Math.floor(s / 86400)
  const h = Math.floor((s % 86400) / 3600)
  const m = Math.floor((s % 3600) / 60)
  const r = s % 60
  if (d) return `${d}d ${h}h ${m}m ${r}s`
  if (h) return `${h}h ${m}m ${r}s`
  if (m) return `${m}m ${r}s`
  return `${r}s`
}

export function pct(part: number, whole: number): string {
  if (!whole) return '—'
  return `${((part / whole) * 100).toFixed(part === whole ? 0 : 1)}%`
}

export function successRatio(part: number, whole: number): number {
  if (!whole) return 0
  return Math.max(0, Math.min(1, part / whole))
}
