import test from 'node:test'
import assert from 'node:assert/strict'
import { formatNumber, formatStatusCount } from '../../src/lib/format.ts'

test('formatNumber formats integers with grouping and preserves placeholders', () => {
  assert.equal(formatNumber(0, 'zh'), '0')
  assert.equal(formatNumber(22854, 'zh'), '22,854')
  assert.equal(formatNumber(22854, 'en'), '22,854')
  assert.equal(formatNumber('15472', 'en'), '15,472')
  assert.equal(formatNumber('…', 'zh'), '…')
  assert.equal(formatNumber(Number.NaN, 'en'), '…')
})

test('formatStatusCount preserves FW-019 unknown placeholder and real zero semantics', () => {
  assert.equal(formatStatusCount({ known: false, symbols: null }, 'symbols', 'zh'), '…')
  assert.equal(formatStatusCount({ known: true, symbols: 0 }, 'symbols', 'zh'), '0')
  assert.equal(formatStatusCount({ known: true, symbols: 22854, footprints: 15472 }, 'symbols', 'zh'), '22,854')
  assert.equal(formatStatusCount({ known: true, symbols: 22854, footprints: 15472 }, 'footprints', 'en'), '15,472')
})
