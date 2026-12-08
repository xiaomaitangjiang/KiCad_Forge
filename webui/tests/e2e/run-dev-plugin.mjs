import assert from 'node:assert/strict'
import fs from 'node:fs'
import {spawn} from 'node:child_process'
import {once} from 'node:events'
import {fileURLToPath} from 'node:url'
import path from 'node:path'
import {runAppFixture} from '../support/plugin-e2e-harness.mjs'

await runAppFixture('dev-plugin', async ({root, launch, stop, waitFor}) => {
  const id = 'external.dev.fixture'
  const dir = path.join(root, '外置 插件 fixture')
  const write = (file, content) => fs.writeFileSync(path.join(dir, file), content)
  fs.mkdirSync(path.join(dir, 'src'), {recursive:true})
  const manifest = {manifestVersion:2, id, name:'External fixture', version:'1.0.0',
    one_click:true, frontend:{root:'dist',entry:'index.js',styles:['style.css']},
    python:{entry:'main.py',actions:[{id:'ping',name:'Ping',trigger:'inline'}]}}
  write('manifest.json', JSON.stringify(manifest))
  const js = version => "import './style.css'\n" + 'export default {name:"fixture", apply(){document.body.dataset.externalDev="' + version + '"}}'
  const py = version => 'print(\'{"ok":true,"version":' + version + '}\')\n'
  write('main.py', py(1))
  write('src/index.ts', js('first'))
  write('src/style.css', 'body { --dev-fixture: first }')
  const cli = fileURLToPath(new URL('../../packages/plugin-cli/bin/kiforge-plugin.mjs', import.meta.url))
  const watcher = spawn(process.execPath, [cli, 'dev', '--dir', dir, '--no-typecheck'], {stdio:['ignore','pipe','pipe']})
  let messages = ''
  watcher.stdout.on('data', chunk => { messages += chunk })
  watcher.stderr.on('data', chunk => { messages += chunk })
  try {
    await waitFor(() => messages.includes('Published '), 15000, 'initial external build')
    const options = {args:['--dev-plugin-dir',dir]}
    let session = await launch(options)
    async function version() {
      const result = await fetch(session.origin + '/api/tasks',{method:'POST',headers:{'content-type':'application/json'},body:JSON.stringify({plugin_id:id,action:'ping',args:{}})})
      assert.equal(result.status,200, await result.clone().text())
      const {task_id} = await result.json()
      const task = await waitFor(async () => {
        const state = await (await fetch(session.origin + '/api/tasks/' + task_id)).json()
        return ['failed','succeeded'].includes(state.state) && state
      },10000,'Python action')
      assert.equal(task.state,'succeeded',JSON.stringify(task))
      return task.result.version
    }
    async function view(expected) {
      await waitFor(async () => await session.cdp.eval('document.body?.dataset.externalDev') === expected &&
        await session.cdp.eval('getComputedStyle(document.body).getPropertyValue("--dev-fixture").trim()') === expected,
      15000,'external plugin JS and CSS: ' + expected)
    }
    await view('first')
    assert.equal(await version(),1)
    write('main.py',py(2))
    write('src/index.ts',js('second'))
    write('src/style.css','body { --dev-fixture: second }')
    write('next.py',py(3))
    manifest.python.entry = 'next.py'
    write('manifest.json', JSON.stringify(manifest))
    await waitFor(() => fs.readFileSync(path.join(dir,'dist/index.js'),'utf8').includes('second') &&
      fs.readFileSync(path.join(dir,'dist/style.css'),'utf8').includes('second'),15000,'updated dev build')
    await session.cdp.send('Page.reload')
    await view('second')
    assert.equal(await version(),2)
    await stop(session)
    session = await launch({env: {KFORGE_DEV_PLUGIN_DIRS: dir}})
    assert.equal(await version(),3)
    for (const child of fs.readdirSync(path.join(root,'plugins'))) {
      const file = path.join(root,'plugins',child,'manifest.json')
      if (fs.existsSync(file)) assert.notEqual(JSON.parse(fs.readFileSync(file,'utf8')).id,id)
    }
    await stop(session)
  } finally {
    if (watcher.exitCode === null && !watcher.signalCode) {
      const stopped = once(watcher,'exit')
      watcher.kill()
      await stopped
    }
  }
})
