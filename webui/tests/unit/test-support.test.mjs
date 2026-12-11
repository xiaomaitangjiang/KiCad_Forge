import assert from 'node:assert/strict'
import { EventEmitter } from 'node:events'
import {
  existsSync, lstatSync, mkdirSync, mkdtempSync,
  readdirSync, readFileSync, rmdirSync, rmSync, symlinkSync, writeFileSync,
} from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import test from 'node:test'
import { fileURLToPath } from 'node:url'
import vm from 'node:vm'

import { stopEdge as stopCdpEdge } from '../support/cdp.mjs'
import { copyRuntime, seedFixtureLanguage } from '../support/plugin-e2e-harness.mjs'
import { installWebView2CiPolicy } from '../support/webview2-ci-policy.mjs'

const here = path.dirname(fileURLToPath(import.meta.url))
const profilesBeforeImport = readdirSync(os.tmpdir()).filter(n => n.startsWith('kforge-lcsc-edge-'))
const runner = await import('../browser/run-lcsc-browser.mjs')

// ---------- support/cdp.mjs: stopEdge ----------

function childFixture() {
  return Object.assign(new EventEmitter(), {
    pid: 4242, exitCode: null, signalCode: null,
    kill() { assert.fail('must not kill a process after a failed taskkill') },
  })
}

test('stopEdge waits for a late child exit after taskkill reports a missing PID', async () => {
  const child = childFixture()
  await stopCdpEdge(child, {
    platform: 'win32', exitTimeoutMs: 300,
    spawnKill(pid) {
      assert.equal(pid, child.pid)
      const killer = new EventEmitter()
      setImmediate(() => {
        killer.emit('exit', 128)
        setTimeout(() => { child.exitCode = 0; child.emit('exit', 0) }, 20)
      })
      return killer
    },
  })
  assert.equal(child.exitCode, 0)
})

test('stopEdge accepts a confirmed signal exit during taskkill', async () => {
  const child = childFixture()
  await stopCdpEdge(child, {
    platform: 'win32', exitTimeoutMs: 300,
    spawnKill() {
      const killer = new EventEmitter()
      setImmediate(() => {
        child.signalCode = 'SIGTERM'
        child.emit('exit', null, 'SIGTERM')
        killer.emit('exit', 128)
      })
      return killer
    },
  })
  assert.equal(child.exitCode, null)
  assert.equal(child.signalCode, 'SIGTERM')
})

test('stopEdge keeps taskkill failure visible when the child remains alive', async () => {
  const child = childFixture()
  await assert.rejects(stopCdpEdge(child, {
    platform: 'win32', exitTimeoutMs: 30,
    spawnKill() {
      const killer = new EventEmitter()
      setImmediate(() => killer.emit('exit', 128))
      return killer
    },
  }), /taskkill exited 128/)
  assert.equal(child.exitCode, null)
})

test('stopEdge does not treat a child error as proof that it exited', async () => {
  const child = childFixture()
  child.on('error', () => {})
  await assert.rejects(stopCdpEdge(child, {
    platform: 'win32', exitTimeoutMs: 30,
    spawnKill() {
      const killer = new EventEmitter()
      setImmediate(() => {
        killer.emit('exit', 128)
        setImmediate(() => child.emit('error', new Error('termination denied')))
      })
      return killer
    },
  }), /taskkill exited 128/)
  assert.equal(child.exitCode, null)
  assert.equal(child.signalCode, null)
})

// ---------- support/plugin-e2e-harness.mjs ----------

test('app fixture seeds its Chinese scenario language and preserves an explicit preference', async () => {
  for (const saved of [null, 'en', 'zh']) {
    const storage = new Map(saved ? [['kf-lang', saved]] : [])
    const document = { documentElement: { lang: saved === 'zh' ? 'zh-CN' : 'en' } }
    let reloads = 0
    const cdp = {
      async eval(source) {
        return vm.runInNewContext(source, { document, localStorage: { getItem: (key) => storage.get(key) ?? null, setItem: (key, value) => storage.set(key, value) } })
      },
      async send(method) {
        assert.equal(method, 'Page.reload')
        reloads++
        document.documentElement.lang = storage.get('kf-lang') === 'zh' ? 'zh-CN' : 'en'
      },
    }
    await seedFixtureLanguage(cdp)
    assert.equal(storage.get('kf-lang'), saved ?? 'zh')
    assert.equal(reloads, saved === null ? 1 : 0)
    await seedFixtureLanguage(cdp)
    assert.equal(reloads, saved === null ? 1 : 0, 'the same document must not reload twice')
  }
})

function copyFixture(t) {
  const root = mkdtempSync(path.join(os.tmpdir(), 'kf-e2e-copy-test-'))
  t.after(() => rmSync(root, { recursive: true, force: true, maxRetries: 3, retryDelay: 100 }))
  const source = path.join(root, 'source')
  const target = path.join(root, 'target')
  mkdirSync(path.join(source, 'data'), { recursive: true })
  mkdirSync(target)
  const write = (relative, text = 'fixture') => {
    const destination = path.join(source, relative)
    mkdirSync(path.dirname(destination), { recursive: true })
    writeFileSync(destination, text)
  }
  write('KiCad_Forge.exe', 'not an executable; never started')
  return { root, source, target, write }
}

test('app fixture copies only runtime assets and creates its own empty data', (t) => {
  const { source, target, write } = copyFixture(t)
  for (const item of ['libstdc++-6.dll', 'webui/index.html', 'plugins/demo/manifest.json', 'plugins/demo/frontend/dist/index.js', 'config/types.json', 'licenses/MIT.txt']) write(item)
  for (const directory of ['data', 'node_modules', 'fetched', 'staging', '.git', '__pycache__']) write(`plugins/demo/${directory}/private.txt`, 'must not be copied')
  write('plugins/demo/frontend/node_modules/private.txt', 'must not be copied')
  write('unrelated.exe')
  write('meta.db', 'must not be copied')
  write('private/archive.txt', 'must not be copied')
  copyRuntime(source, target)
  assert.deepEqual(readdirSync(path.join(target, 'data')), [])
  assert.equal(readFileSync(path.join(target, 'KiCad_Forge.exe'), 'utf8'), 'not an executable; never started')
  assert.equal(readFileSync(path.join(target, 'plugins/demo/frontend/dist/index.js'), 'utf8'), 'fixture')
  assert.equal(existsSync(path.join(target, 'libstdc++-6.dll')), true)
  for (const directory of ['data', 'node_modules', 'fetched', 'staging', '.git', '__pycache__']) assert.equal(existsSync(path.join(target, 'plugins/demo', directory)), false)
  assert.equal(existsSync(path.join(target, 'plugins/demo/frontend/node_modules')), false)
  for (const item of ['unrelated.exe', 'meta.db', 'private']) assert.equal(existsSync(path.join(target, item)), false)
})

test('app fixture refuses a source containing user data before copying', (t) => {
  const { source, target, write } = copyFixture(t)
  write('data/meta.db', 'private database placeholder')
  assert.throws(() => copyRuntime(source, target), /refusing app source with non-empty data/)
  assert.deepEqual(readdirSync(target), [])
})

test('app fixture requires an explicit portable data directory', (t) => {
  const { source, target } = copyFixture(t)
  rmdirSync(path.join(source, 'data'))
  assert.throws(() => copyRuntime(source, target), /empty data directory/)
  assert.deepEqual(readdirSync(target), [])
})

test('excluded dependency junctions are ignored without following them', (t) => {
  const { root, source, target, write } = copyFixture(t)
  write('plugins/demo/frontend/dist/index.js')
  const outside = path.join(root, 'outside')
  mkdirSync(outside)
  writeFileSync(path.join(outside, 'private.txt'), 'never copy this')
  symlinkSync(outside, path.join(source, 'plugins/demo/frontend/node_modules'), process.platform === 'win32' ? 'junction' : 'dir')
  copyRuntime(source, target)
  assert.equal(existsSync(path.join(target, 'plugins/demo/frontend/node_modules')), false)
  assert.equal(readFileSync(path.join(outside, 'private.txt'), 'utf8'), 'never copy this')
})

test('unrecognized runtime links are rejected instead of traversed', (t) => {
  const { root, source, target, write } = copyFixture(t)
  write('plugins/demo/manifest.json')
  const outside = path.join(root, 'outside')
  mkdirSync(outside)
  writeFileSync(path.join(outside, 'private.txt'), 'never copy this')
  symlinkSync(outside, path.join(source, 'plugins/demo/escape'), process.platform === 'win32' ? 'junction' : 'dir')
  assert.throws(() => copyRuntime(source, target), /must not contain symlinks/)
  assert.equal(existsSync(path.join(target, 'plugins/demo/escape/private.txt')), false)
})

// ---------- support/webview2-ci-policy.mjs ----------

function registry(initial = {}) {
  const values = new Map(Object.entries(initial))
  return {
    values,
    get(key) { return values.get(key) ?? null },
    set(key, value) { values.set(key, value) },
    remove(key) { values.delete(key) },
  }
}
const policyOptions = { platform: 'win32', githubActions: 'true', enabled: '1', port: 50123, profile: 'C:\\fixture space\\profile' }

test('WebView2 machine policy requires Windows and explicit GitHub CI opt-in', () => {
  for (const override of [{ platform: 'linux' }, { githubActions: '' }, { githubActions: 'false' }, { enabled: '' }, { enabled: '0' }]) {
    const backend = registry()
    const restore = installWebView2CiPolicy({ ...policyOptions, ...override, registry: backend })
    assert.equal(backend.values.size, 0)
    restore()
    assert.equal(backend.values.size, 0)
  }
})

test('WebView2 CI policies affect only the test app and restore previous values and types', () => {
  const existing = { kind: 'ExpandString', value: '%TEMP%\\existing' }
  const backend = registry({ UserDataFolder: existing })
  const restore = installWebView2CiPolicy({ ...policyOptions, registry: backend })
  assert.deepEqual(backend.values.get('AdditionalBrowserArguments'), { kind: 'String', value: '--remote-debugging-port=50123' })
  assert.deepEqual(backend.values.get('UserDataFolder'), { kind: 'String', value: policyOptions.profile })
  restore()
  assert.deepEqual([...backend.values], [['UserDataFolder', existing]])
})

test('WebView2 policy installation failure restores already changed values', () => {
  const existing = { kind: 'String', value: 'old arguments' }
  const backend = registry({ AdditionalBrowserArguments: existing })
  const originalSet = backend.set
  backend.set = (key, value) => {
    if (key === 'UserDataFolder') throw new Error('registry write denied')
    originalSet(key, value)
  }
  assert.throws(() => installWebView2CiPolicy({ ...policyOptions, registry: backend }), /registry write denied/)
  assert.deepEqual([...backend.values], [['AdditionalBrowserArguments', existing]])
})

test('WebView2 CI rejects invalid debugging ports before touching policy', () => {
  for (const port of [0, -1, 65536, '123; command']) {
    const backend = registry()
    assert.throws(() => installWebView2CiPolicy({ ...policyOptions, port, registry: backend }), /invalid.*port/)
    assert.equal(backend.values.size, 0)
  }
})

test('WebView2 policy restoration failure stays visible to CI', () => {
  const backend = registry()
  const restore = installWebView2CiPolicy({ ...policyOptions, registry: backend })
  backend.remove = () => { throw new Error('registry cleanup denied') }
  assert.throws(restore, (error) => error instanceof AggregateError && error.errors.length === 2)
})

// ---------- browser/run-lcsc-browser.mjs self-tests ----------

test('runner：import 不创建 profile，profile 只落在本次临时根里且拒绝越界路径', () => {
  const added = readdirSync(os.tmpdir())
    .filter(n => n.startsWith(runner.PROFILE_PREFIX) && !profilesBeforeImport.includes(n))
  assert.deepEqual(added, [], 'importing the runner must not create profile dirs')

  const tempRoot = runner.createTempRoot()
  try {
    assert.ok(path.basename(tempRoot).startsWith(runner.TEMP_ROOT_PREFIX))
    const profile = runner.createProfileDir(tempRoot)
    assert.ok(path.basename(profile).startsWith(runner.PROFILE_PREFIX))
    assert.equal(path.dirname(path.resolve(profile)), path.resolve(tempRoot))
    assert.throws(() => runner.removeProfileDir(tempRoot, tempRoot), /refusing/)
    assert.throws(() => runner.removeProfileDir(os.tmpdir(), tempRoot), /refusing/)
    assert.throws(() => runner.removeProfileDir(path.parse(profile).root, tempRoot), /refusing/)
    assert.throws(() => runner.removeProfileDir(path.join(tempRoot, 'other-dir'), tempRoot), /refusing/)
    assert.throws(() => runner.removeProfileDir('', tempRoot), /refusing/)
    assert.throws(() => runner.removeProfileDir(profile, ''), /tempRoot/)
    runner.removeProfileDir(profile, tempRoot)
    assert.equal(readdirSync(tempRoot).length, 0)
  } finally {
    runner.removeTempRoot(tempRoot)
  }
})

const symlinkDir = (target, linkPath) => symlinkSync(
  target, linkPath, process.platform === 'win32' ? 'junction' : 'dir')

test('runner：临时根或 profile 是 junction/symlink 时拒绝删除，目标原样保留', () => {
  const decoy = runner.createTempRoot()
  const keep = path.join(decoy, 'keep.txt')
  writeFileSync(keep, 'must survive')
  const linkRoot = path.join(os.tmpdir(), `${runner.TEMP_ROOT_PREFIX}link-${process.pid}-${Date.now()}`)
  try {
    symlinkDir(decoy, linkRoot)
    assert.equal(lstatSync(linkRoot).isSymbolicLink(), true)
    assert.throws(() => runner.removeTempRoot(linkRoot), /symlink or junction/)
    assert.throws(() => runner.removeProfileDir(linkRoot, linkRoot), /symlink or junction/)
    assert.throws(() => runner.removeProfileDir(path.join(linkRoot, `${runner.PROFILE_PREFIX}x`), linkRoot),
      /symlink or junction/)
    assert.equal(existsSync(decoy), true)
    assert.equal(readFileSync(keep, 'utf8'), 'must survive')
  } finally {
    rmSync(linkRoot, { force: true, maxRetries: 5 })
  }

  const tempRoot = runner.createTempRoot()
  const linkProfile = path.join(tempRoot, `${runner.PROFILE_PREFIX}link`)
  try {
    symlinkDir(decoy, linkProfile)
    assert.throws(() => runner.removeProfileDir(linkProfile, tempRoot), /refusing/)
    assert.equal(readFileSync(keep, 'utf8'), 'must survive')
  } finally {
    rmSync(linkProfile, { force: true, maxRetries: 5 })
    runner.removeTempRoot(decoy)
    runner.removeTempRoot(tempRoot)
  }
})

test('runner：resolveMode 覆盖默认/types/import-progress/type-matching 与拒绝 --legacy/混用', () => {
  assert.equal(runner.resolveMode([], {}), 'new')
  assert.equal(runner.resolveMode([], { KFORGE_LCSC_MODE: 'legacy' }), 'new')
  assert.equal(runner.resolveMode(['--types'], { KFORGE_LCSC_MODE: 'legacy' }), 'types')
  assert.equal(runner.resolveMode(['--import-progress'], { KFORGE_LCSC_MODE: 'legacy' }), 'types')
  assert.equal(runner.resolveMode(['--type-matching'], { KFORGE_LCSC_MODE: 'legacy' }), 'type-matching')
  for (const args of [
    ['--legacy'], ['--types', '--legacy'], ['--legacy', '--types'],
    ['--type-matching', '--legacy'], ['--type-matching', '--types'],
    ['--import-progress', '--types'], ['--import-progress', '--type-matching'],
  ]) {
    assert.throws(() => runner.resolveMode(args, {}))
  }
  assert.ok(existsSync(path.join(here, '..', 'browser', 'type-management-browser.html')))
  assert.ok(existsSync(path.join(here, '..', 'browser', 'type-management-browser.jsx')))
})

class FakeSocket {
  constructor() { this.handlers = new Map(); this.sent = [] }
  addEventListener(type, fn) {
    if (!this.handlers.has(type)) this.handlers.set(type, [])
    this.handlers.get(type).push(fn)
  }
  send(raw) { this.sent.push(JSON.parse(raw)) }
  emit(type, payload) { for (const fn of this.handlers.get(type) || []) fn(payload) }
  reply(message) { this.emit('message', { data: JSON.stringify(message) }) }
  lastSent() { return this.sent.at(-1) }
}

function replyAfter(socket, delayMs, build) {
  return new Promise((resolve) => setTimeout(() => {
    socket.reply(build(socket.lastSent()))
    resolve()
  }, delayMs))
}

test('runner Cdp：超时、断线、单次超时覆盖与 eval 回包', async () => {
  const silent = new FakeSocket()
  const cdp = new runner.Cdp(silent, { timeoutMs: 40 })
  await assert.rejects(() => cdp.send('Page.enable'), /timed out after 40ms/)
  await assert.rejects(() => cdp.eval('1'), /Runtime\.evaluate timed out after 40ms/)

  const closing = new FakeSocket()
  const cdp2 = new runner.Cdp(closing, { timeoutMs: 5000 })
  const pending = cdp2.send('Runtime.evaluate', {})
  closing.emit('close', {})
  await assert.rejects(() => pending, /cdp socket closed/)
  await assert.rejects(() => cdp2.send('Runtime.enable', {}), /cdp socket closed/)

  const overrideSocket = new FakeSocket()
  const overrideCdp = new runner.Cdp(overrideSocket, { timeoutMs: 60 })
  const replied = replyAfter(overrideSocket, 130, (msg) => ({ id: msg.id, result: { result: { value: 42 } } }))
  assert.equal(await overrideCdp.eval('1 + 41', { timeoutMs: 800 }), 42)
  await replied
  assert.equal(overrideSocket.lastSent().method, 'Runtime.evaluate')

  const expireSocket = new FakeSocket()
  const expireCdp = new runner.Cdp(expireSocket, { timeoutMs: 5000 })
  await assert.rejects(expireCdp.send('Page.enable', {}, { timeoutMs: 40 }), /timed out after 40ms/)
})

test('runner：validateOutcome / validateNativeOutcome / withTimeout 严控 0/0 与畸形结果', async () => {
  assert.throws(() => runner.validateOutcome(null, 'new'), /no outcome/)
  assert.throws(() => runner.validateOutcome({ mode: 'new', results: [] }, 'new'), /0\/0/)
  assert.throws(() => runner.validateOutcome({ mode: 'new' }, 'new'), /no scenario results/)
  assert.throws(() => runner.validateOutcome({ mode: 'legacy', results: [{ name: 'a', ok: true }] }, 'new'), /mode/)
  assert.throws(() => runner.validateOutcome({ mode: 'new', results: [null] }, 'new'), /malformed/)
  assert.equal(runner.validateOutcome({ mode: 'new', results: [{ name: 'a', ok: true }] }, 'new').length, 1)
  assert.equal(runner.validateOutcome({ mode: 'type-matching', results: [{ name: '真实组件', ok: true }] }, 'type-matching').length, 1)

  assert.throws(() => runner.validateNativeOutcome([]), /0\/0/)
  assert.throws(() => runner.validateNativeOutcome(null), /0\/0/)
  assert.throws(() => runner.validateNativeOutcome([{ name: 'a', ok: true }]), /malformed/)
  assert.throws(() => runner.validateNativeOutcome([{ name: 'a', ok: true, viewport: '1280x900' }]), /viewport 960x640/)
  assert.equal(runner.validateNativeOutcome([
    { name: 'a', ok: true, viewport: '1280x900' },
    { name: 'b', ok: false, viewport: '960x640', error: 'boom' },
  ]).length, 2)

  await assert.rejects(() => runner.withTimeout(new Promise(() => {}), 30, 'hang'), /timed out/)
  assert.equal(await runner.withTimeout(Promise.resolve('v'), 1000, 'fast'), 'v')
})

function fakeProc({ pid = 4242, exitCode = null, signalCode = null } = {}) {
  const listeners = { exit: [], error: [] }
  const proc = {
    pid, exitCode, signalCode, killed: false,
    on(type, fn) { (listeners[type] ||= []).push(fn); return proc },
    once(type, fn) { return proc.on(type, fn) },
    emit(type, ...args) { for (const fn of (listeners[type] || []).splice(0)) fn(...args) },
    kill() { proc.killed = true },
  }
  return proc
}
const isWindows = process.platform === 'win32'
const nextTick = () => new Promise(r => setImmediate(r))

test('runner stopEdge：已退出跳过、存活先 taskkill、超时补刀、卡死报错', async () => {
  const attempted = []
  const spawnKill = (pid) => { attempted.push(pid); return fakeProc() }
  for (const dead of [
    fakeProc({ pid: 4294967290, exitCode: 0 }),
    fakeProc({ pid: 4294967290, exitCode: null, signalCode: 'SIGKILL' }),
  ]) {
    assert.equal(await runner.withTimeout(runner.stopEdge(dead, { spawnKill }), 1000, 'exited'), undefined)
    assert.equal(dead.killed, false)
  }
  assert.deepEqual(attempted, [])

  const alive = fakeProc({ pid: 4242 })
  const killer = fakeProc()
  const pending = runner.stopEdge(alive, {
    spawnKill: (pid) => { attempted.push(pid); return killer },
    exitTimeoutMs: 300,
  })
  await nextTick()
  assert.deepEqual(attempted, isWindows ? [4242] : [])
  if (isWindows) { killer.emit('exit', 0); await nextTick() }
  alive.exitCode = 0
  alive.emit('exit')
  await runner.withTimeout(pending, 2000, 'alive')
  assert.equal(alive.killed, false)

  const fallback = fakeProc({ pid: 4243 })
  fallback.kill = () => { fallback.killed = true; fallback.exitCode = 0; fallback.emit('exit') }
  await runner.withTimeout(runner.stopEdge(fallback, {
    spawnKill: () => { const k = fakeProc(); setImmediate(() => k.emit('exit', 0)); return k },
    exitTimeoutMs: 50,
  }), 3000, 'fallback')
  assert.equal(fallback.killed, true)

  const stuck = fakeProc({ pid: 4245 })
  await assert.rejects(
    () => runner.withTimeout(runner.stopEdge(stuck, {
      spawnKill: () => { const k = fakeProc(); setImmediate(() => k.emit('exit', 0)); return k },
      exitTimeoutMs: 50,
    }), 3000, 'stuck'),
    /did not exit/,
  )
  assert.equal(stuck.killed, true)
})
