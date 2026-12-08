import assert from 'node:assert/strict'
import test from 'node:test'
import { loadGraphicPreview } from '../../src/services/graphicPreview.ts'

test('detail preview recovers when the renderer is temporarily busy', async () => {
  let calls = 0
  const blob = await loadGraphicPreview('/preview', new AbortController().signal, async () =>
    ++calls === 1 ? new Response('{}', { status: 429 }) : new Response('<svg/>'))
  assert.equal(await blob.text(), '<svg/>')
  assert.equal(calls, 2)
})

test('missing graphics are reported without retrying', async () => {
  let calls = 0
  await assert.rejects(loadGraphicPreview('/preview', new AbortController().signal, async () => {
    ++calls
    return Response.json({ error: 'Source missing' }, { status: 404 })
  }), /Source missing/)
  assert.equal(calls, 1)
})
