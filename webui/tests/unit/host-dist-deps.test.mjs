import { test } from 'node:test'
import assert from 'node:assert/strict'
import { existsSync, readdirSync, readFileSync } from 'node:fs'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

const dist = fileURLToPath(new URL('../../dist/', import.meta.url))

test('host output excludes the Cordis runtime', {
  skip: existsSync(dist) ? false : 'Build webui/dist to inspect production assets',
}, () => {
  for (const asset of readdirSync(path.join(dist, 'assets'))) {
    assert.doesNotMatch(asset, /cordis/i)
  }
  for (const file of readdirSync(dist, { recursive: true }).filter(file => file.endsWith('.js'))) {
    assert.ok(!readFileSync(path.join(dist, file), 'utf8').includes('INACTIVE_EFFECT'),
      `Unexpected Cordis runtime in ${file}`)
  }
})
