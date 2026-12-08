// Out-of-tree installation uses exactly the tarballs under test and the
// third-party versions/integrities already fixed by the repository locks.
import assert from 'node:assert/strict'
import { execFileSync, spawnSync } from 'node:child_process'
import { createHash } from 'node:crypto'
import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

const repo = fileURLToPath(new URL('../', import.meta.url))
const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'kiforge-independent-'))
const seed = path.join(temp, 'prepare')
const project = path.join(temp, 'external')
const cache = path.join(temp, 'cache')
const read = file => JSON.parse(fs.readFileSync(file, 'utf8'))
const write = (file, obj) => fs.writeFileSync(file, JSON.stringify(obj, null, 2))
function install(cwd, npmCache, offline) {
  const args = ['ci', '--cache', npmCache, '--no-audit', '--no-fund']
  if (offline) args.push('--offline')
  const opts = {cwd, encoding: 'utf8'}
  return process.platform === 'win32'
    ? spawnSync(process.execPath, [path.join(path.dirname(process.execPath), 'node_modules/npm/bin/npm-cli.js'), ...args], opts)
    : spawnSync('npm', args, opts)
}
try {
  fs.mkdirSync(seed)
  execFileSync(process.execPath, [path.join(repo, 'scripts/pack_plugin_packages.mjs'), seed], {stdio: 'inherit'})
  const host = read(path.join(repo, 'webui/package-lock.json')).packages
  const cli = read(path.join(repo, 'webui/packages/plugin-cli/package-lock.json'))
  const packages = {...cli.packages}
  const dependencies = {}
  for (const slug of ['plugin-sdk', 'plugin-cli']) {
    const pkg = read(path.join(repo, 'webui/packages', slug, 'package.json'))
    const file = 'kiforge-' + slug + '-' + pkg.version + '.tgz'
    const resolved = 'file:' + file
    const integrity = 'sha512-' + createHash('sha512').update(fs.readFileSync(path.join(seed, file))).digest('base64')
    dependencies[pkg.name] = resolved
    packages['node_modules/' + pkg.name] = {...pkg, resolved, integrity}
  }
  for (const name of ['react','@types/react','csstype']) {
    const key = 'node_modules/' + name
    packages[key] = {...host[key], dev: false}
  }
  dependencies.react = packages['node_modules/react'].version
  dependencies['@types/react'] = packages['node_modules/@types/react'].version
  packages[''] = {name: 'external-plugin-test', version: '1.0.0', dependencies}
  write(path.join(seed, 'package.json'), {...packages[''], private: true, type: 'module'})
  write(path.join(seed, 'package-lock.json'), {name: packages[''].name, version: '1.0.0', lockfileVersion: 3, requires: true, packages})
  write(path.join(seed, 'tsconfig.json'), {extends:'@kiforge/plugin-cli/tsconfig.base.json',include:['src']})
  write(path.join(seed, 'manifest.json'), {id:'external',frontend:{root:'dist',entry:'index.js',styles:['style.css']}})
  fs.mkdirSync(path.join(seed, 'src'))
  fs.writeFileSync(path.join(seed,'src/style.css'), 'p { color: green }')
  const source = "import {definePlugin} from '@kiforge/plugin-sdk'\nimport './style.css'\nexport const view = <p>external</p>\nexport default definePlugin({ name:'external', apply() {} })"
  fs.writeFileSync(path.join(seed,'src/index.tsx'), source)
  fs.cpSync(seed, project, {recursive:true})
  let result = install(seed, cache, false)
  assert.equal(result.status, 0, result.stderr)
  result = install(project, path.join(temp,'empty-cache'), true)
  assert.notEqual(result.status, 0)
  result = install(project, cache, true)
  assert.equal(result.status, 0, result.stderr)
  const run = command => spawnSync(process.execPath,[path.join(project,'node_modules/@kiforge/plugin-cli/bin/kiforge-plugin.mjs'), command],{cwd:project, encoding:'utf8'})
  result = run('typecheck')
  assert.equal(result.status, 0, result.stderr + result.stdout)
  const entry = path.join(project,'src/index.tsx')
  fs.appendFileSync(entry, "\nimport {sidebarPanel} from '@kiforge/plugin-sdk'\nconst wrong: typeof sidebarPanel.name = 'wrong.slot'\n")
  result = run('typecheck')
  assert.notEqual(result.status, 0)
  assert.match(result.stdout, /wrong.slot/)
  fs.writeFileSync(entry, source)
  result = run('build')
  assert.equal(result.status, 0, result.stderr)
  const bundle = fs.readFileSync(path.join(project,'dist/index.js'),'utf8')
  assert.match(bundle, /from ["']react\/jsx-runtime["']/)
  assert.match(bundle, /from ["']@kiforge\/plugin-sdk["']/)
  assert.ok(fs.statSync(path.join(project,'dist/style.css')).size)
  console.log('Out-of-tree locked offline installation, type fixtures and bundle: PASS')
} finally {
  fs.rmSync(temp, {recursive:true,force:true,maxRetries:3})
}
