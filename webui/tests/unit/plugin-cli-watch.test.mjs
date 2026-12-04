import {test} from 'node:test'
import assert from 'node:assert/strict'
import {spawn, spawnSync} from 'node:child_process'
import {once} from 'node:events'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import {fileURLToPath, pathToFileURL} from 'node:url'
import {setTimeout as delay} from 'node:timers/promises'

const bin = fileURLToPath(new URL('../../packages/plugin-cli/bin/kiforge-plugin.mjs', import.meta.url))
test('watch publishes complete builds and a new process recovers the output after termination', {timeout:45000}, async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(),'kiforge-watch-'))
  const src = path.join(dir,'src')
  const out = path.join(dir,'dist')
  fs.mkdirSync(src)
  fs.writeFileSync(path.join(dir,'package.json'),'{"type":"module"}')
  const write = (name,text) => fs.writeFileSync(path.join(src,name),text)
  const run = (...args) => spawnSync(process.execPath,[bin,...args,'--dir',dir],{encoding:'utf8'})
  const entry = path.join(out,'index.js')
  const code = "export const lazy = () => import('./lazy.ts')\n"
  write('index.ts',"import './style.css'\n" + code)
  write('style.css','p { color: green }')
  write('lazy.ts','export const n = 1')
  let child
  let logs = ''
  async function until(condition) {
    for (let i = 0; i < 150; i++) {
      if (condition()) return
      if (child?.exitCode != null) throw new Error(logs)
      await delay(100)
    }
    throw new Error(logs || 'watch timeout')
  }
  try {
    assert.notEqual(run('build','--out-dir','.').status,0)
    assert.notEqual(run('build','--out-dir','src').status,0)
    child = spawn(process.execPath,[bin,'dev','--no-typecheck','--dir',dir],{stdio:['ignore','pipe','pipe']})
    child.stdout.on('data', data => { logs += data })
    child.stderr.on('data', data => { logs += data })
    await until(() => logs.includes('Published '))
    assert.equal((await (await import(pathToFileURL(entry))).lazy()).n,1)
    assert.ok(fs.existsSync(path.join(out,'style.css')))
    assert.match(run('build').stderr,/busy/)
    const previous = fs.readFileSync(entry,'utf8')
    write('index.ts','export const =')
    await until(() => /parse error|unexpected|expected/i.test(logs))
    assert.equal(fs.readFileSync(entry,'utf8'),previous)
    write('index.ts',code + 'export const fixed = 2')
    await until(() => fs.readFileSync(entry,'utf8').includes('fixed'))
    assert.equal(fs.existsSync(path.join(out,'style.css')),false)
    write('lazy.ts','export const n = 3')
    await until(() => fs.readdirSync(path.join(out,'chunks')).length >= 2)
    const exited = once(child,'exit')
    child.kill('SIGKILL')
    await exited
    child = null
    const result = run('build')
    assert.equal(result.status,0,result.stderr)
    assert.equal(fs.readdirSync(path.join(out,'chunks')).length,1)
    assert.equal((await (await import(pathToFileURL(entry) + '?final')).lazy()).n,3)
  } finally {
    if (child && child.exitCode === null && !child.signalCode) {
      const exited = once(child,'exit')
      child.kill('SIGKILL')
      await exited
    }
    fs.rmSync(dir,{recursive:true,force:true,maxRetries:3})
  }
})
