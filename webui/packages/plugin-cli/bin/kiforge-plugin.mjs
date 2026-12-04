#!/usr/bin/env node
import path from 'node:path'
import { parseArgs } from 'node:util'
import { fork, spawn } from 'node:child_process'
import { fileURLToPath } from 'node:url'
import metadata from '../package.json' with { type: 'json' }

const [command, ...args] = process.argv.slice(2)
const usage = 'kiforge-plugin build|dev|typecheck [--dir <project>] (use --help for options)'
const definitions = {
  build: ['dir', 'entry', 'out-dir', 'typecheck'],
  dev: ['dir', 'entry', 'out-dir', 'no-typecheck'],
  typecheck: ['dir', 'tsconfig'],
}
function tsc(dir, config, watch = false) {
  const bin = fileURLToPath(import.meta.resolve('typescript/bin/tsc'))
  const args = ['-p', config, '--noEmit']
  if (watch) {
    return fork(bin, [...args, '--watch', '--preserveWatchOutput'], {
      cwd: dir, stdio: ['inherit', 'inherit', 'inherit', 'ipc'],
      execArgv: ['--import', new URL('../src/watch-parent.mjs', import.meta.url).href],
    })
  }
  return spawn(process.execPath, [bin, ...args], {cwd: dir, stdio: 'inherit'})
}
async function main() {
  if (command === '--version') return console.log(metadata.version)
  if (command === '--help' || args.includes('--help')) {
    console.log(usage)
    for (const [name, flags] of Object.entries(definitions)) console.log(name, flags.map(key => '--' + key).join(' '))
    return
  }
  if (!Object.hasOwn(definitions, command)) throw new Error(usage)
  const options = Object.fromEntries(definitions[command].map(key => [key, {type: ['typecheck','no-typecheck'].includes(key) ? 'boolean' : 'string'}]))
  const {values} = parseArgs({args, options})
  const dir = path.resolve(values.dir ?? '.')
  if (command === 'typecheck' || values.typecheck) {
    const child = tsc(dir, values.tsconfig ?? 'tsconfig.json')
    const code = await new Promise((resolve, reject) => child.once('error', reject).once('exit', resolve))
    if (code !== 0) { process.exitCode = code ?? 1; return }
    if (command === 'typecheck') return
  }
  const { runBuild } = await import('../src/build.mjs')
  await runBuild(dir, values, command === 'dev', () => tsc(dir, 'tsconfig.json', true))
}
main().catch(error => { console.error(error.message); process.exitCode = 1 })
