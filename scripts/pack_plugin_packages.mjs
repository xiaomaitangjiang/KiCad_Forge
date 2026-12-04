import { execFileSync } from 'node:child_process'
import { copyFileSync, mkdirSync, mkdtempSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

const root = fileURLToPath(new URL('../', import.meta.url))
const webui = path.join(root, 'webui')
const sdk = path.join(webui, 'packages', 'plugin-sdk')
const staging = mkdtempSync(path.join(tmpdir(), 'kiforge-pack-'))
const destination = process.argv[2] ? path.resolve(process.argv[2]) : mkdtempSync(path.join(tmpdir(), 'kiforge-packages-'))
mkdirSync(destination, {recursive: true})
function pack(cwd) {
  const args = ['pack', '--json', '--pack-destination', destination]
  const opts = {cwd, encoding: 'utf8'}
  const result = process.platform === 'win32'
    ? execFileSync(process.execPath, [path.join(path.dirname(process.execPath), 'node_modules/npm/bin/npm-cli.js'), ...args], opts)
    : execFileSync('npm', args, opts)
  return JSON.parse(result)[0]
}
try {
  for (const name of ['package.json', 'README.md']) copyFileSync(path.join(sdk, name), path.join(staging, name))
  execFileSync(process.execPath, [path.join(webui, 'node_modules/typescript/bin/tsc'), '-p', sdk, '--outDir', path.join(staging, 'dist')], {stdio: 'inherit'})
  const artifact = pack(staging)
  const expected = ['README.md', 'dist/index.d.ts', 'dist/index.js', 'package.json']
  if (JSON.stringify(artifact.files.map(f => f.path).sort()) !== JSON.stringify(expected)) throw new Error('Unexpected SDK tarball contents')
  console.log(path.join(destination, artifact.filename))
  console.log(path.join(destination, pack(path.join(webui, 'packages/plugin-cli')).filename))
} finally {
  rmSync(staging, {recursive: true, force: true})
}
