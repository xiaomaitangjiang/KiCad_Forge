import fs from 'node:fs'
import path from 'node:path'
import { createHash, randomUUID } from 'node:crypto'
import { DatabaseSync } from 'node:sqlite'

export function physical(file) {
  if (fs.existsSync(file)) return fs.realpathSync.native(file)
  return path.join(physical(path.dirname(file)), path.basename(file))
}
export function inside(root, candidate) {
  const rel = path.relative(root, candidate)
  return !rel || (!rel.startsWith('..' + path.sep) && rel !== '..' && !path.isAbsolute(rel))
}
function json(file, value) {
  const tmp = file + '.new'
  fs.writeFileSync(tmp, JSON.stringify(value))
  fs.renameSync(tmp, file)
}
function read(file, fallback) {
  return fs.existsSync(file) ? JSON.parse(fs.readFileSync(file, 'utf8')) : fallback
}
function asset(root, name) {
  const target = path.resolve(root, name)
  if (!name || path.isAbsolute(name) || !inside(root, target) || target === root || physical(target) !== target)
    throw new Error('Unsafe output file: ' + name)
  return target
}
export function beginPublish(output) {
  output = physical(output)
  const parent = path.dirname(output)
  fs.mkdirSync(parent, {recursive: true})
  const key = createHash('sha256').update(process.platform === 'win32' ? output.toLowerCase() : output).digest('hex')
  const state = path.join(parent, '.kiforge-cli-' + key)
  fs.mkdirSync(state, {recursive: true})
  if (physical(state) !== state) throw new Error('Redirected state directory: ' + state)
  // SQLite's file lock is released by the OS if a watcher is killed. This
  // avoids racing a second publisher when reclaiming stale PID files.
  const lock = new DatabaseSync(path.toNamespacedPath(asset(state, 'lock.sqlite')))
  try { lock.exec('BEGIN EXCLUSIVE') }
  catch (error) {
    lock.close()
    if (error.errcode === 5) throw new Error('Output directory is busy: ' + output)
    throw error
  }
  const manifest = path.join(state, 'published.json')
  const journal = path.join(state, 'pending.json')
  const backups = path.join(state, 'backup')
  const staging = path.join(state, 'bundle')
  function recover() {
    const pending = read(journal, null)
    if (!pending) return
    if (read(manifest, {}).id !== pending.id) {
      for (const {name, existed} of pending.files) {
        const target = asset(output, name)
        if (existed) fs.copyFileSync(asset(backups, name), target)
        else fs.rmSync(target, {force: true})
      }
    }
    fs.unlinkSync(journal)
  }
  function clean() {
    const snapshot = read(manifest, null)
    if (!snapshot) return
    for (const name of snapshot.retained) fs.rmSync(asset(output, name), {force: true})
    json(manifest, {...snapshot, retained: []})
  }
  function publish(names, inputs) {
    recover()
    const previous = read(manifest, {files: [], retained: []})
    const current = new Set(names)
    const stale = previous.files.filter(name => !current.has(name))
    const retained = [...new Set([...previous.retained, ...stale])].filter(name => !current.has(name) && /^(chunks|assets)\//.test(name))
    const changes = [...names, ...stale.filter(name => !retained.includes(name))]
    // Commit the fixed entry last, after dependencies and stylesheet.
    changes.sort((a,b) => Number(a === 'index.js') - Number(b === 'index.js'))
    fs.mkdirSync(output, {recursive: true})
    fs.rmSync(backups, {force: true, recursive: true})
    const files = changes.map(name => {
      const target = asset(output, name)
      if (inputs.some(input => path.relative(target, input) === '')) throw new Error('Output overlaps input: ' + target)
      const existed = fs.existsSync(target)
      if (existed) {
        const backup = asset(backups, name)
        fs.mkdirSync(path.dirname(backup), {recursive: true})
        fs.copyFileSync(target, backup)
      }
      return {name, existed}
    })
    const id = randomUUID()
    json(journal, {id, files})
    try {
      for (const {name} of files) {
        const target = asset(output, name)
        if (!current.has(name)) { fs.rmSync(target, {force: true}); continue }
        fs.mkdirSync(path.dirname(target), {recursive: true})
        fs.renameSync(asset(staging, name), target)
      }
      json(manifest, {id, files: names, retained})
      fs.unlinkSync(journal)
    } catch (error) { recover(); throw error }
  }
  try { recover() } catch (e) { lock.close(); throw e }
  return {staging, publish, close() {
    try {
      recover()
      clean()
      for (const dir of [backups, staging]) fs.rmSync(dir, {recursive: true, force: true})
    } finally { lock.close() }
  }}
}
