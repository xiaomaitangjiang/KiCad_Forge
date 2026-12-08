// 统一的数字与统计格式化：按当前语言输出千分位，同时保持 FW-019 的未知占位（…）与真实 0 语义。
import { statusCountText } from './desktopSession.ts'

const formatterCache = new Map<string, Intl.NumberFormat>()

function getNumberFormatter(locale?: string) {
  const key = typeof locale === 'string' && locale.trim() ? locale.trim() : 'en'
  const cached = formatterCache.get(key)
  if (cached) return cached
  let formatter
  try {
    formatter = new Intl.NumberFormat(key)
  } catch {
    formatter = new Intl.NumberFormat('en')
  }
  formatterCache.set(key, formatter)
  return formatter
}

/// 格式化有限数值（整数/浮点）；占位符或非数值文本原样返回。
export function formatNumber(value: unknown, locale?: string) {
  if (typeof value === 'number') {
    if (!Number.isFinite(value)) return '…'
    return getNumberFormatter(locale).format(value)
  }
  if (typeof value === 'string') {
    const trimmed = value.trim()
    if (!trimmed || trimmed === '…') return trimmed || '…'
    if (/^-?\d+$/.test(trimmed)) {
      const parsed = Number(trimmed)
      if (Number.isSafeInteger(parsed)) return getNumberFormatter(locale).format(parsed)
    }
    return value
  }
  return '…'
}

/// 沿用 statusCountText 的校验与占位规则（FW-019）：未知保持 …，合法整数做千分位格式化。
export function formatStatusCount(snapshot: Parameters<typeof statusCountText>[0], key: Parameters<typeof statusCountText>[1], locale?: string) {
  const raw = statusCountText(snapshot, key)
  if (raw === '…') return '…'
  return formatNumber(Number(raw), locale)
}
