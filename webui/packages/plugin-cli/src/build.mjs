import fs from 'node:fs'
import path from 'node:path'
import { build } from 'vite'
import react from '@vitejs/plugin-react'
import { beginPublish, physical, inside } from './publish.mjs'

const shared = ['react', 'react-dom', 'react-dom/client', 'react/jsx-runtime', 'react-i18next', '@kiforge/plugin-sdk']
export async function runBuild(dir, flags, watch, startTypes) {
  dir = physical(dir)
  const entry = flags.entry ? path.resolve(dir, flags.entry) : ['index.tsx', 'index.ts'].map(n => path.join(dir, 'src', n)).find(fs.existsSync)
  if (!entry || !fs.statSync(entry).isFile()) throw new Error('Missing plugin entry under ' + dir)
  const output = physical(path.resolve(dir, flags['out-dir'] ?? 'dist'))
  const manifest = [dir, path.dirname(dir)].map(d => path.join(d, 'manifest.json')).find(fs.existsSync)
  if (inside(output, dir) || inside(output, physical(entry)) || inside(physical(path.join(dir, 'src')), output) || (manifest && inside(output, manifest)))
    throw new Error('Output overlaps plugin sources: ' + output)
  const publisher = beginPublish(output)
  const publisherPlugin = {
    name: 'kiforge-publish', enforce: 'post',
    writeBundle(_opts, bundle) {
      const names = Object.keys(bundle)
      publisher.publish(names, this.getModuleIds ? [...this.getModuleIds()].filter(fs.existsSync).map(physical) : [])
      if (manifest) {
        try {
          const frontend = JSON.parse(fs.readFileSync(manifest, 'utf8')).frontend
          const root = path.resolve(path.dirname(manifest), frontend.root)
          const relativeOutput = name => path.relative(output, physical(path.resolve(root, name))).split(path.sep).join('/')
          const styles = (frontend.styles ?? []).map(relativeOutput)
          if (relativeOutput(frontend.entry) !== 'index.js' ||
              styles.some(name => !names.includes(name)) || (names.includes('style.css') && !styles.includes('style.css')))
            console.warn('Check frontend.root, entry and styles in ' + manifest)
        } catch (e) { console.warn('Cannot check manifest:', e.message) }
      }
      console.log('Published ' + output + (watch ? ' — refresh host window' : ''))
    },
  }
  let watcher, types, manifestWatch
  let closing = false
  async function close() {
    if (closing) return
    closing = true
    try { manifestWatch?.close(); types?.kill(); await watcher?.close() }
    finally { publisher.close() }
  }
  try {
    const result = await build({
      configFile: false, root: dir, publicDir: false, plugins: [react(), publisherPlugin],
      build: {target: 'es2022', minify: false, outDir: publisher.staging, emptyOutDir: true,
        watch: watch ? {} : null,
        lib: {entry, formats: ['es'], fileName: () => 'index.js', cssFileName: 'style'},
        rollupOptions: {external: shared, output: {
          chunkFileNames: 'chunks/[name]-[hash].js',
          assetFileNames: asset => asset.names?.includes('style.css') ? 'style.css' : 'assets/[name]-[hash][extname]',
        }},
      },
    })
    if (!watch) return await close()
    watcher = result
    watcher.on('event', event => { if (event.code === 'ERROR') console.error(event.error.message); if (event.code === 'BUNDLE_END') void event.result.close() })
    if (!flags['no-typecheck']) types = startTypes()
    if (manifest) {
      manifestWatch = fs.watch(path.dirname(manifest), (_event, name) => {
        if (name === path.basename(manifest)) console.warn('Manifest changed. Restart the host.')
      })
      console.log('Start host: KiCad_Forge --dev-plugin-dir "' + path.dirname(manifest) + '"')
    }
    process.once('SIGINT', close)
    process.once('SIGTERM', close)
  } catch (e) { await close(); throw e }
}
