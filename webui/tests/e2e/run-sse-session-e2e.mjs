// Real Edge + WebView2 E2E checks for SSE and fallback heartbeats.
import { spawn } from 'node:child_process'
import { createWriteStream, existsSync, mkdtempSync, mkdirSync, readdirSync, readFileSync, rmSync } from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import { fileURLToPath } from 'node:url'
import { Cdp, stopEdge } from '../support/cdp.mjs'
import { check, copyRuntime, requireOptIn, runAppFixture } from '../support/plugin-e2e-harness.mjs'

if (!requireOptIn('KFORGE_IMPORTS_E2E')) process.exit(0)

const repo = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..', '..', '..')
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms))

function findEdge() {
  const candidates = [
    process.env.EDGE_PATH,
    'C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe',
    'C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe',
  ].filter(Boolean)
  const hit = candidates.find((p) => existsSync(p))
  if (!hit) throw new Error('Edge executable not found (set EDGE_PATH)')
  return hit
}

function sanitizedEnv() {
  const env = { ...process.env }
  for (const key of Object.keys(env)) {
    if (key.startsWith('GIT_')) delete env[key]
  }
  return env
}

function exited(child) {
  return child.exitCode !== null || child.signalCode !== null
}

async function waitForExit(child, ms) {
  if (exited(child)) return child.exitCode ?? child.signalCode
  return new Promise((resolve) => {
    const finish = () => {
      clearTimeout(timer)
      child.removeListener('exit', finish)
      resolve(exited(child) ? (child.exitCode ?? child.signalCode) : null)
    }
    const timer = setTimeout(finish, ms)
    child.once('exit', finish)
    if (exited(child)) finish()
  })
}

async function killTree(child) {
  if (exited(child)) return
  const killer = spawn('taskkill', ['/pid', String(child.pid), '/T', '/F'], { stdio: 'ignore', windowsHide: true })
  killer.on('error', () => {})
  await waitForExit(killer, 10000)
  await waitForExit(child, 10000)
}

async function waitFor(fn, ms, label) {
  const deadline = Date.now() + ms
  let last
  while (Date.now() < deadline) {
    try {
      const value = await fn()
      if (value) return value
    } catch (error) {
      last = error
    }
    await sleep(100)
  }
  throw new Error(`timeout waiting for ${label}${last ? `: ${last.message}` : ''}`)
}

function findServerUrlInLogs(root, stdoutBuf) {
  const match = stdoutBuf.match(/http:\/\/127\.0\.0\.1:\d+/)
  if (match) return match[0]
  const dataDir = path.join(root, 'data')
  if (!existsSync(dataDir)) return null
  for (const file of readdirSync(dataDir)) {
    if (!file.endsWith('.log')) continue
    try {
      const text = readFileSync(path.join(dataDir, file), 'utf8')
      const m = text.match(/http:\/\/127\.0\.0\.1:\d+/g)
      if (m && m.length > 0) return m[m.length - 1]
    } catch { /* ignore transient log rotation */ }
  }
  return null
}

async function launchHeadlessServer(root, heartbeatTimeoutMs, logPath) {
  const logStream = createWriteStream(logPath, { flags: 'a' })
  let captured = ''
  const app = spawn(
    path.join(root, 'KiCad_Forge.exe'),
    ['--headless', '--no-auto-import', '--heartbeat-timeout-ms', String(heartbeatTimeoutMs)],
    { cwd: root, env: sanitizedEnv(), stdio: ['ignore', 'pipe', 'pipe'], windowsHide: true },
  )
  app.stdout.on('data', (chunk) => {
    const s = chunk.toString('utf8')
    captured += s
    logStream.write(s)
  })
  app.stderr.on('data', (chunk) => {
    const s = chunk.toString('utf8')
    captured += s
    logStream.write(s)
  })
  app.once('close', () => logStream.end())

  const origin = await waitFor(async () => {
    if (exited(app)) throw new Error(`headless server exited prematurely (${app.exitCode ?? app.signalCode})`)
    const url = findServerUrlInLogs(root, captured)
    if (!url) return null
    const res = await fetch(`${url}/api/symbols?format=page&limit=1`, { signal: AbortSignal.timeout(1500) })
    if (!res.ok) return null
    const json = await res.json()
    return Array.isArray(json?.items) && 'data_revision' in json ? url : null
  }, 15000, 'headless server ready')

  return { app, origin }
}

async function launchHeadlessEdge(edgePath, profileDir) {
  let debugPort = null
  const child = spawn(edgePath, [
    '--headless=new',
    '--edge-skip-compat-layer-relaunch',
    '--remote-debugging-port=0',
    `--user-data-dir=${profileDir}`,
    '--no-first-run',
    '--no-default-browser-check',
    '--disable-gpu',
    '--disable-extensions',
    '--disable-background-networking',
    '--window-size=1280,900',
    'about:blank',
  ], { stdio: ['ignore', 'pipe', 'pipe'], windowsHide: true })

  let stderr = ''
  const inspect = (chunk) => {
    const text = chunk.toString('utf8')
    stderr += text
    const m = stderr.match(/DevTools listening on ws:\/\/127\.0\.0\.1:(\d+)\//)
    if (m) debugPort = Number(m[1])
  }
  child.stdout.on('data', inspect)
  child.stderr.on('data', inspect)

  await waitFor(() => {
    if (exited(child)) throw new Error(`Edge exited prematurely (${child.exitCode ?? child.signalCode}): ${stderr}`)
    return debugPort
  }, 15000, 'Edge DevTools port')

  return { child, debugPort }
}

async function connectTarget(webSocketUrl, onConsoleError) {
  const socket = new WebSocket(webSocketUrl)
  await new Promise((resolve, reject) => {
    const timer = setTimeout(() => { socket.close(); reject(new Error('CDP WebSocket timeout')) }, 5000)
    socket.addEventListener('open', () => { clearTimeout(timer); resolve() }, { once: true })
    socket.addEventListener('error', () => { clearTimeout(timer); reject(new Error('CDP WebSocket failed')) }, { once: true })
  })
  const cdp = new Cdp(socket, { timeoutMs: 15000, onConsoleError })
  await cdp.send('Runtime.enable')
  await cdp.send('Page.enable')
  return cdp
}

async function openTab(debugPort, url = 'about:blank', initScript = null) {
  const res = await fetch(`http://127.0.0.1:${debugPort}/json/new?${encodeURIComponent(initScript ? 'about:blank' : url)}`, { method: 'PUT' })
  check(res.ok, `failed to open Edge tab: HTTP ${res.status}`)
  const target = await res.json()
  const errors = []
  const cdp = await connectTarget(target.webSocketDebuggerUrl, (msg) => errors.push(msg))
  if (initScript) {
    await cdp.send('Page.addScriptToEvaluateOnNewDocument', { source: initScript })
    await cdp.send('Page.navigate', { url })
  }
  return { id: target.id, cdp, errors }
}

async function closeTab(debugPort, tab) {
  try { tab.cdp.failAll(new Error('tab closing')); tab.cdp.socket.close() } catch { /* ignore */ }
  const res = await fetch(`http://127.0.0.1:${debugPort}/json/close/${tab.id}`)
  if (!res.ok) throw new Error(`failed to close tab ${tab.id}: HTTP ${res.status}`)
}

async function openSseStream(origin) {
  const controller = new AbortController()
  const res = await fetch(`${origin}/api/events`, { signal: controller.signal })
  if (!res.ok) {
    controller.abort()
    return { status: res.status, controller: null, reader: null }
  }
  check(res.headers.get('content-type')?.includes('text/event-stream'), 'SSE content-type mismatch')
  const reader = res.body.getReader()
  const decoder = new TextDecoder()
  let buf = ''
  const deadline = Date.now() + 5000
  while (!buf.includes('\n\n') && Date.now() < deadline) {
    const { done, value } = await reader.read()
    if (done) break
    buf += decoder.decode(value, { stream: true })
  }
  check(buf.includes(': connected\n\n'), `invalid SSE handshake: ${buf}`)
  return { status: res.status, controller, reader }
}

const STATUS_INSTRUMENT_SCRIPT = `
  window.__statusCalls = 0;
  const __origFetch = window.fetch.bind(window);
  window.fetch = (...args) => {
    const raw = typeof args[0] === 'string' ? args[0] : (args[0]?.url || '');
    if (raw.includes('/api/status')) window.__statusCalls += 1;
    return __origFetch(...args);
  };
`

async function scenario1ExternalBrowserMultiTab(sourceRoot, edgePath, resultsDir) {
  const temp = mkdtempSync(path.join(os.tmpdir(), 'kf-sse-s1-'))
  copyRuntime(sourceRoot, temp)
  const profileDir = path.join(temp, 'edge-profile')
  mkdirSync(profileDir, { recursive: true })
  let app = null
  let edge = null
  const tabs = []
  const directStreams = []

  try {
    const server = await launchHeadlessServer(temp, 5000, path.join(resultsDir, 'sse-s1.app.log'))
    app = server.app
    const origin = server.origin

    const cfgRes = await fetch(`${origin}/api/config`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ active_component_library: '' }),
    })
    check(cfgRes.ok, `configure empty active_component_library HTTP ${cfgRes.status}`)
    const cfgJson = await cfgRes.json()
    check(cfgJson?.ok === true, `configure empty active_component_library failed: ${JSON.stringify(cfgJson)}`)

    edge = await launchHeadlessEdge(edgePath, profileDir)
    for (let i = 0; i < 7; i += 1) {
      const tab = await openTab(edge.debugPort, `${origin}/`, i === 0 ? STATUS_INSTRUMENT_SCRIPT : null)
      tabs.push(tab)
    }

    for (let i = 0; i < tabs.length; i += 1) {
      await waitFor(
        () => tabs[i].cdp.eval(`Boolean(document.querySelector('.workbench'))`),
        15000,
        `tab ${i + 1} workbench ready`,
      )
    }

    // SharedWorker SSE replaces periodic status polling while connected.
    // Opening the other six tabs may leave the instrumented one backgrounded.
    // Measure the foreground cadence here; freezing that tab is tested below.
    await tabs[0].cdp.send('Page.bringToFront')
    await sleep(1000)
    const statusBefore = await tabs[0].cdp.eval('window.__statusCalls')
    await sleep(2500)
    const statusAfter = await tabs[0].cdp.eval('window.__statusCalls')
    check(statusBefore > 0 && statusAfter === statusBefore, `unexpected status polling with shared SSE, got ${statusBefore} -> ${statusAfter}`)

    // SharedWorker uses 1 SSE slot across all 7 tabs; 3 more direct streams saturate the 4-slot cap.
    for (let i = 0; i < 3; i += 1) {
      const stream = await openSseStream(origin)
      check(stream.status === 200, `expected direct SSE stream ${i + 1} HTTP 200, got ${stream.status}`)
      directStreams.push(stream)
    }
    const overflow = await fetch(`${origin}/api/events`, { signal: AbortSignal.timeout(3000) })
    check(overflow.status === 503, `expected 5th SSE stream HTTP 503, got ${overflow.status}`)
    await overflow.body?.cancel().catch(() => {})

    while (directStreams.length > 0) {
      const s = directStreams.pop()
      try { s.controller?.abort() } catch { /* ignore */ }
      try { await s.reader?.cancel() } catch { /* ignore */ }
    }
    await sleep(1000)

    // Concurrent page queries across all 7 tabs must respond cleanly.
    const pageResults = await Promise.all(
      tabs.map((tab) => tab.cdp.eval(`fetch('/api/symbols?format=page&limit=20').then((r) => r.json())`)),
    )
    check(pageResults.every((p) => Array.isArray(p?.items) && 'data_revision' in p), `concurrent /api/symbols page failed across tabs: ${JSON.stringify(pageResults)}`)

    // Freeze Tab 1 and verify Tab 2 still receives data.changed broadcasts without reloading.
    await tabs[0].cdp.send('Page.setWebLifecycleState', { state: 'frozen' })
    const createLib = await fetch(`${origin}/api/libraries`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ action: 'create', name: 'FrozenTabCheck' }),
    })
    check(createLib.ok, `create FrozenTabCheck HTTP ${createLib.status}`)
    const createdJson = await createLib.json()
    check(createdJson?.ok !== false && !createdJson?.error, `create FrozenTabCheck failed: ${JSON.stringify(createdJson)}`)

    try {
      await waitFor(
        () => tabs[1].cdp.eval(`(document.body.textContent || '').includes('FrozenTabCheck')`),
        10000,
        'Tab 2 renders FrozenTabCheck via data.changed while Tab 1 is frozen',
      )
    } catch (error) {
      if (tabs[1].errors.length > 0) {
        console.error('Tab 2 console errors:', tabs[1].errors)
      }
      throw error
    }
    await tabs[0].cdp.send('Page.setWebLifecycleState', { state: 'active' })

    // Idle > 5000ms timeout: SharedWorker SSE keeps server alive.
    await sleep(6000)
    const aliveAfterIdle = await (await fetch(`${origin}/api/symbols?format=page&limit=1`)).json()
    check(Array.isArray(aliveAfterIdle?.items), 'server died while 7 tabs still connected')

    // Reload Tab 1 and verify recovery.
    await tabs[0].cdp.send('Page.reload')
    await waitFor(() => tabs[0].cdp.eval(`Boolean(document.querySelector('.workbench'))`), 15000, 'Tab 1 reload')

    // Close Tabs 2..7; remaining Tab 1 keeps server alive past 5s.
    while (tabs.length > 1) {
      await closeTab(edge.debugPort, tabs.pop())
    }
    await sleep(6000)
    const aliveWithOneTab = await (await fetch(`${origin}/api/symbols?format=page&limit=1`)).json()
    check(Array.isArray(aliveWithOneTab?.items), 'server died with 1 remaining browser tab')

    // Close last app tab; SharedWorker detaches SSE and server exits cleanly within timeout + grace.
    await closeTab(edge.debugPort, tabs.pop())
    const exitCode = await waitForExit(app, 12000)
    check(exitCode === 0, `expected clean exit 0 after closing last tab, got ${exitCode}`)
    console.log('sse-session-e2e scenario 1 (7 tabs, frozen tab, reload, last-tab exit): PASS')
  } finally {
    while (directStreams.length > 0) {
      const s = directStreams.pop()
      try { s.controller?.abort() } catch { /* ignore */ }
    }
    for (const tab of tabs) {
      try { tab.cdp.failAll(new Error('cleanup')); tab.cdp.socket.close() } catch { /* ignore */ }
    }
    if (edge?.child) await stopEdge(edge.child).catch(() => {})
    if (app && !exited(app)) await killTree(app).catch(() => {})
    rmSync(temp, { recursive: true, force: true, maxRetries: 5, retryDelay: 300 })
  }
}

async function scenario2NoSharedWorker(sourceRoot, edgePath, resultsDir) {
  const temp = mkdtempSync(path.join(os.tmpdir(), 'kf-sse-s2-'))
  copyRuntime(sourceRoot, temp)
  const profileDir = path.join(temp, 'edge-profile')
  mkdirSync(profileDir, { recursive: true })
  let app = null
  let edge = null
  const tabs = []

  try {
    const server = await launchHeadlessServer(temp, 5000, path.join(resultsDir, 'sse-s2.app.log'))
    app = server.app
    const origin = server.origin

    edge = await launchHeadlessEdge(edgePath, profileDir)
    const noWorkerInit = `
      try { delete window.SharedWorker } catch {}
      window.SharedWorker = undefined;
      ${STATUS_INSTRUMENT_SCRIPT}
    `
    const tab = await openTab(edge.debugPort, `${origin}/`, noWorkerInit)
    tabs.push(tab)

    await waitFor(() => tab.cdp.eval(`Boolean(document.querySelector('.workbench'))`), 15000, 'fallback tab ready')
    const hasSharedWorker = await tab.cdp.eval('Boolean(window.SharedWorker)')
    check(!hasSharedWorker, 'SharedWorker should be disabled in fallback scenario')

    const initialCalls = await tab.cdp.eval('window.__statusCalls')
    // The heartbeat must keep the session alive past the timeout without SSE.
    await sleep(6000)
    const alive = await (await fetch(`${origin}/api/symbols?format=page&limit=1`)).json()
    check(Array.isArray(alive?.items), 'server died despite /api/status renewal')
    const statusCalls = await tab.cdp.eval('window.__statusCalls')
    check(statusCalls >= initialCalls + 4, `expected recurring /api/status renewals without SharedWorker, got ${statusCalls}`)

    await closeTab(edge.debugPort, tabs.pop())
    const exitCode = await waitForExit(app, 12000)
    check(exitCode === 0, `expected clean exit 0 after closing fallback tab, got ${exitCode}`)
    console.log('sse-session-e2e scenario 2 (heartbeat without SharedWorker): PASS')
  } finally {
    for (const tab of tabs) {
      try { tab.cdp.failAll(new Error('cleanup')); tab.cdp.socket.close() } catch { /* ignore */ }
    }
    if (edge?.child) await stopEdge(edge.child).catch(() => {})
    if (app && !exited(app)) await killTree(app).catch(() => {})
    rmSync(temp, { recursive: true, force: true, maxRetries: 5, retryDelay: 300 })
  }
}

async function scenario3RealWebView2Session() {
  await runAppFixture('sse-session-webview2', async ({ launch, json, waitFor }) => {
    const { app, origin, cdp } = await launch()
    await waitFor(() => cdp.eval(`Boolean(document.querySelector('.workbench'))`), 15000, 'WebView2 workbench ready')

    // The native client also stops polling after SSE connects.
    await sleep(1000)
    const statusBefore = await cdp.eval(`performance.getEntriesByType('resource').filter((e) => e.name.includes('/api/status')).length`)
    await sleep(2500)
    const statusAfter = await cdp.eval(`performance.getEntriesByType('resource').filter((e) => e.name.includes('/api/status')).length`)
    check(statusBefore > 0 && statusAfter === statusBefore, `unexpected WebView2 status polling with SSE, got ${statusBefore} -> ${statusAfter}`)

    // Reload WebView2 page cleanly.
    await cdp.send('Page.reload')
    await waitFor(() => cdp.eval(`Boolean(document.querySelector('.workbench'))`), 15000, 'WebView2 workbench after reload')

    // Minimize host window and confirm backend stays responsive.
    await cdp.eval(`window.kforge_window("minimize")`)
    await sleep(1000)
    const pageAfterMin = await json(`${origin}/api/symbols?format=page&limit=1`)
    check(Array.isArray(pageAfterMin?.items), 'backend unresponsive while WebView2 minimized')

    // Close host window via JS bridge and confirm process exits cleanly with code 0.
    try {
      await cdp.eval(`window.kforge_window("close")`, { timeoutMs: 3000 })
    } catch { /* window closes while replying */ }
    const exitCode = await waitForExit(app, 10000)
    check(exitCode === 0, `expected clean WebView2 exit 0 on window close, got ${exitCode}`)
  })
}

async function main() {
  check(process.platform === 'win32', 'run-sse-session-e2e requires Windows')
  check(process.env.KFORGE_BUILD_ROOT, 'set KFORGE_BUILD_ROOT to an empty-data packaged app')
  const sourceRoot = path.resolve(process.env.KFORGE_BUILD_ROOT)
  check(existsSync(path.join(sourceRoot, 'KiCad_Forge.exe')), `missing KiCad_Forge.exe in ${sourceRoot}`)
  const resultsDir = path.resolve(process.env.KFORGE_TEST_RESULTS || path.join(repo, 'test-results', 'plugin-e2e'))
  mkdirSync(resultsDir, { recursive: true })
  const edgePath = findEdge()

  await scenario1ExternalBrowserMultiTab(sourceRoot, edgePath, resultsDir)
  await scenario2NoSharedWorker(sourceRoot, edgePath, resultsDir)
  await scenario3RealWebView2Session()
  console.log('SSE session E2E passed (3/3 scenarios)')
}

main().catch((error) => {
  console.error(error?.stack || error?.message || String(error))
  process.exit(1)
})
