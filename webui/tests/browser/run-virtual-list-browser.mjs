// Headless Edge + Vite + CDP browser test for 20,000-row virtualized SymbolTable.
//
//   node webui/tests/browser/run-virtual-list-browser.mjs
//
// Reuses local Edge installation (no Playwright/browser download).

import { spawn } from 'node:child_process'
import { existsSync, mkdtempSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import path from 'node:path'
import { fileURLToPath } from 'node:url'
import { createServer } from 'vite'
import react from '@vitejs/plugin-react'
import { Cdp, stopEdge } from '../support/cdp.mjs'

const here = path.dirname(fileURLToPath(import.meta.url))
const webuiRoot = path.resolve(here, '..', '..')

const EDGE_CANDIDATES = [
  process.env.EDGE_PATH,
  'C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe',
  'C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe',
].filter(Boolean)

const sleep = (ms) => new Promise(r => setTimeout(r, ms))

async function waitFor(fn, timeoutMs, label) {
  const deadline = Date.now() + timeoutMs
  let last = null
  while (Date.now() < deadline) {
    try {
      const value = await fn()
      if (value) return value
    } catch (err) { last = err }
    await sleep(100)
  }
  throw new Error(`timeout waiting for ${label}${last ? `: ${last.message}` : ''}`)
}

async function main() {
  const edgePath = EDGE_CANDIDATES.find(p => existsSync(p))
  if (!edgePath) {
    console.error('Edge executable not found')
    process.exit(2)
  }

  const tempRoot = mkdtempSync(path.join(tmpdir(), 'kforge-vlist-run-'))
  const profileDir = mkdtempSync(path.join(tempRoot, 'edge-'))
  let vite = null
  let edge = null
  let cdp = null

  try {
    vite = await createServer({
      root: webuiRoot,
      cacheDir: path.join(tempRoot, 'vite-cache'),
      configFile: false,
      plugins: [react()],
      resolve: { dedupe: ['react', 'react-dom'] },
      optimizeDeps: {
        entries: ['tests/browser/virtual-list-browser.html'],
        include: [
          'react', 'react-dom', 'react-dom/client', 'react/jsx-runtime', 'react/jsx-dev-runtime',
          '@tanstack/react-virtual', '@base-ui/react/menu',
          'use-sync-external-store/shim', 'use-sync-external-store/shim/with-selector',
        ],
      },
      server: { host: '127.0.0.1', port: 0, strictPort: false },
      logLevel: 'silent',
    })
    await vite.listen()
    const address = vite.httpServer.address()
    const pageUrl = `http://127.0.0.1:${address.port}/tests/browser/virtual-list-browser.html`

    edge = spawn(edgePath, [
      '--headless=new',
      '--edge-skip-compat-layer-relaunch',
      '--disable-gpu',
      '--no-first-run',
      '--no-default-browser-check',
      '--remote-debugging-port=0',
      `--user-data-dir=${profileDir}`,
      '--window-size=1280,900',
      'about:blank',
    ], { stdio: ['ignore', 'pipe', 'pipe'] })

    let debugPort = null
    const onData = (chunk) => {
      const match = String(chunk).match(/DevTools listening on ws:\/\/127\.0\.0\.1:(\d+)\//)
      if (match) debugPort = Number(match[1])
    }
    edge.stderr.on('data', onData)
    edge.stdout.on('data', onData)

    await waitFor(() => debugPort, 15000, 'Edge DevTools port')

    const target = await waitFor(async () => {
      const res = await fetch(`http://127.0.0.1:${debugPort}/json/list`)
      const list = await res.json()
      return list.find(t => t.type === 'page' && t.webSocketDebuggerUrl)
    }, 10000, 'Edge page target')

    const consoleErrors = []
    const socket = await new Promise((resolve, reject) => {
      const ws = new WebSocket(target.webSocketDebuggerUrl)
      ws.addEventListener('open', () => resolve(ws), { once: true })
      ws.addEventListener('error', () => reject(new Error('cdp websocket open failed')), { once: true })
    })
    cdp = new Cdp(socket, { timeoutMs: 60000, onConsoleError: (msg) => consoleErrors.push(msg) })
    await cdp.send('Page.enable')
    await cdp.send('Runtime.enable')
    await cdp.send('Emulation.setDeviceMetricsOverride', {
      width: 1280, height: 900, deviceScaleFactor: 1, mobile: false,
    })

    await cdp.send('Page.navigate', { url: pageUrl })
    await waitFor(() => cdp.eval('Boolean(window.__VIRTUAL_LIST_HARNESS__)'), 20000, 'virtual-list harness')

    const report = await cdp.eval('window.__VIRTUAL_LIST_HARNESS__.run()', { timeoutMs: 60000 })
    if (!report || !report.ok) {
      throw new Error(`virtual-list suite failed: ${JSON.stringify(report)}`)
    }
    if (consoleErrors.length > 0) {
      throw new Error(`console errors during virtual-list suite:\n${consoleErrors.join('\n')}`)
    }
    for (const item of report.results) {
      console.log(`  ok   ${item.name}`)
    }
    console.log(`\n[virtual-list] ${report.count}/${report.count} scenarios passed`)
    console.log(`[virtual-list] metrics: ${JSON.stringify(report.metrics)}`)
  } finally {
    if (cdp) { try { cdp.socket?.close() } catch { /* ignore */ } }
    if (edge) { try { await stopEdge(edge) } catch { /* ignore */ } }
    if (vite) { try { await vite.close() } catch { /* ignore */ } }
    try { rmSync(tempRoot, { recursive: true, force: true }) } catch { /* ignore */ }
  }
}

main().catch((err) => {
  console.error(err?.stack || err)
  process.exit(1)
})
