// Native WebView2 exercises the real Git tasks and C++ graphics API in a disposable library.
import { execFileSync } from 'node:child_process'
import { mkdirSync, writeFileSync } from 'node:fs'
import { Agent, request as httpRequest } from 'node:http'
import path from 'node:path'
import { check, requireOptIn, runAppFixture, seedFixtureLanguage } from '../support/plugin-e2e-harness.mjs'

async function verifyClosedGraphicsResponse(origin, status, size, agent) {
  await new Promise((resolve, reject) => {
    let received = false
    let closed = false
    const done = () => { if (received && closed) resolve() }
    const req = httpRequest(origin + '/api/graphics/symbol', {
      agent, method: 'POST', timeout: 5000, headers: {
        'Content-Type': 'application/json', 'Content-Length': size,
        Expect: '100-continue', Connection: 'keep-alive',
      },
    }, res => {
      if (res.statusCode !== status || res.headers.connection !== 'close') {
        reject(new Error('expected ' + status + ' and Connection: close, got ' + res.statusCode + ' and ' + res.headers.connection))
      }
      res.resume()
      res.once('end', () => { received = true; done() })
    })
    req.once('socket', socket => socket.once('close', () => { closed = true; done() }))
    req.once('error', reject)
    req.once('timeout', () => req.destroy(new Error('graphics HTTP body limit did not close the connection')))
    req.flushHeaders()
  })
}

function checkStatus(origin, agent, timeout = 5000) {
  return new Promise((resolve, reject) => {
    const req = httpRequest(origin + '/api/status', { agent, timeout }, response => {
      let body = ''
      response.setEncoding('utf8')
      response.on('data', chunk => { body += chunk })
      response.once('error', reject)
      response.once('end', () => {
        try {
          check(response.statusCode === 200, 'status unavailable: ' + response.statusCode)
          resolve(JSON.parse(body))
        } catch (error) { reject(error) }
      })
    })
    req.once('error', reject)
    req.once('timeout', () => req.destroy(new Error('status request timed out')))
    req.end()
  })
}

async function verifyGraphicsAdmission(origin) {
  // WebView2 startup can occupy the HTTP workers with idle keep-alive sockets.
  // Establish three connections before starting either partial upload's deadline.
  const agent = new Agent({ keepAlive: true, maxSockets: 3 })
  try {
    await Promise.all(Array.from({ length: 3 }, () => checkStatus(origin, agent, 15000)))
    await verifyConcurrentUploads(origin, agent)
  } finally {
    agent.destroy()
  }
}

async function verifyConcurrentUploads(origin, agent) {
  const body = JSON.stringify({ source: { mode: 'content', content: '(footprint "Fixture")' } })
  const uploads = Array.from({ length: 2 }, () => {
    let request
    let finished
    let sending = false
    const complete = new Promise(resolve => { finished = resolve })
    const started = new Promise((resolve, reject) => {
      request = httpRequest(origin + '/api/graphics/footprint', {
        agent, method: 'POST', timeout: 5000, headers: {
          'Content-Type': 'application/json', 'Content-Length': Buffer.byteLength(body),
          Expect: '100-continue',
        },
      }, response => {
        if (!sending) reject(new Error('upload rejected before 100 Continue: ' + response.statusCode))
        response.once('error', finished)
        response.once('end', () => finished())
        response.resume()
      })
      request.once('error', error => { finished(error); reject(error) })
      request.once('continue', () => { sending = true; request.write(body[0]); resolve() })
      request.once('timeout', () => request.destroy(new Error('graphic upload timed out')))
      request.flushHeaders()
    })
    return { started, finish: () => { request.end(body.slice(1)); return complete } }
  })
  let errors
  try {
    await Promise.all(uploads.map(upload => upload.started))
    await checkStatus(origin, agent)
    await verifyClosedGraphicsResponse(origin, 429, Buffer.byteLength(body), agent)
  } finally {
    errors = await Promise.all(uploads.map(upload => upload.finish()))
  }
  for (const error of errors) if (error) throw error
}

async function main() {
  if (!requireOptIn('KFORGE_GIT_WRITE_E2E')) return
  await runAppFixture('git-graphics', async ({ root, launch, json, waitFor }) => {
    const library = path.join(root, 'graphic-library')
    mkdirSync(library)
    const blankConfig = path.join(root, 'git-graphic.config')
    writeFileSync(blankConfig, '')
    const env = {
      GIT_CONFIG_GLOBAL: blankConfig, GIT_CONFIG_NOSYSTEM: '1', GIT_TERMINAL_PROMPT: '0',
      GIT_AUTHOR_NAME: 'Graphic fixture', GIT_AUTHOR_EMAIL: 'graphics@example.invalid',
      GIT_COMMITTER_NAME: 'Graphic fixture', GIT_COMMITTER_EMAIL: 'graphics@example.invalid',
    }
    const inherited = Object.fromEntries(Object.entries(process.env).filter(([key]) => !key.startsWith('GIT_')))
    const git = (...args) => execFileSync('git', ['-C', library, ...args],
      { env: { ...inherited, ...env }, encoding: 'utf8', windowsHide: true }).trim()
    const write = (name, size) => writeFileSync(path.join(library, name + '.kicad_sym'),
      '(kicad_symbol_lib (version 20250827) (generator kicad_symbol_editor)' +
      ' (symbol "' + name + '" (body_styles "Standard" "IEC") ' +
      '(symbol "' + name + '_1_1" (circle (center 0 0) (radius 1))) ' +
      '(symbol "' + name + '_2_2" (circle (center 0 0) (radius 0.5))' +
      ' (rectangle (start -1 -1) (end ' + size + ' 1)))))\n')
    git('init', '-q', '-b', 'main')
    write('Worktree', 1)
    write('Side', 1)
    write('Main', 1)
    git('add', '-A')
    git('commit', '-qm', 'Initial graphics')
    git('checkout', '-qb', 'side')
    write('Side', 2)
    git('commit', '-qam', 'Side symbol')
    git('checkout', '-q', 'main')
    write('Main', 2)
    git('commit', '-qam', 'Main symbol')
    git('merge', '-q', '--no-ff', '-m', 'Graphics merge', 'side')
    const merge = git('rev-parse', 'HEAD')
    write('Worktree', 3)
    mkdirSync(path.join(library, 'Fresh.pretty'))
    writeFileSync(path.join(library, 'Fresh.pretty', 'Slot.kicad_mod'),
      '(footprint "Slot" (layer "F.Cu")' +
      ' (pad "1" thru_hole oval (at 0 0 90) (size 2 3) (drill oval 0.5 1)' +
      ' (layers "*.Cu" "*.Mask"))' +
      ' (fp_line (start -2 -1) (end 2 1) (stroke (width 0.15) (type solid)) (layer "F.SilkS")))\n')

    const { cdp, origin } = await launch({ env })
    await verifyClosedGraphicsResponse(origin, 413, 17 * 1024 * 1024)
    await verifyGraphicsAdmission(origin)
    const added = await json(origin + '/api/component-libraries', {
      method: 'POST', headers: { 'content-type': 'application/json' },
      body: JSON.stringify({ action: 'add', name: 'Graphic fixture', symbol_path: library, footprint_path: '' }),
    })
    check(added.ok === true, 'fixture library registration failed')
    const cfgRes = await json(origin + '/api/plugin-config/com.kicad_forge.git_version', {
      method: 'POST', headers: { 'content-type': 'application/json' },
      body: JSON.stringify({ developerMode: true }),
    })
    check(cfgRes.ok === true, 'failed to enable developerMode for graphic E2E')
    // Page.reload 只表示导航已发起；旧文档仍在时点击会落在即将卸载的页面上，
    // 使 Git 面板从未打开。等 timeOrigin 变化后再操作新文档。
    const beforeReload = Number(await cdp.eval('performance.timeOrigin'))
    if (!await seedFixtureLanguage(cdp)) await cdp.send('Page.reload')
    await waitFor(() => cdp.eval(`performance.timeOrigin !== ${beforeReload}`), 30000, 'document reload')
    const exists = (selector) => cdp.eval('Boolean(document.querySelector(' + JSON.stringify(selector) + '))')
    const click = (selector) => cdp.eval('document.querySelector(' + JSON.stringify(selector) + ')?.click()')
    const clickText = (selector, text) => cdp.eval(
      'Array.from(document.querySelectorAll(' + JSON.stringify(selector) + ')).find(el => el.textContent.trim() === ' +
      JSON.stringify(text) + ')?.click()')
    await waitFor(() => exists('.activitybar .nav-item[title="Git"]'), 20000, 'Git activity')
    await click('.activitybar .nav-item[title="Git"]')
    await waitFor(() => cdp.eval('Array.from(document.querySelectorAll("[data-testid=git-target] option")).some(' +
      'option => option.value === ' + JSON.stringify(library) + ')'), 15000, 'selectable graphic fixture')
    await cdp.eval('(() => { const field = document.querySelector("[data-testid=git-target]"); ' +
      'field.value = ' + JSON.stringify(library) + '; field.dispatchEvent(new Event("change", { bubbles: true })); })()')
    await waitFor(() => exists('[data-testid=git-branch]'), 15000, 'Git status')
    await click('[data-testid=git-tab-diff]')
    const symbol = '.gf-graphic-item-list button[title="Worktree.kicad_sym"]'
    await waitFor(() => exists(symbol), 20000, 'worktree changed objects')
    await click(symbol)
    await waitFor(() => cdp.eval('document.querySelectorAll("[data-testid=git-graphic-view] .gf-graphic-canvas svg").length === 2'),
      20000, 'shared-view symbol pair')
    check(await cdp.eval('Array.from(document.querySelectorAll("[data-testid=git-graphic-view] .gf-graphic-canvas svg"))' +
      '.map(s => s.getAttribute("viewBox")).every((box, _, boxes) => box === boxes[0])'), 'paired viewBox mismatch')
    check(await cdp.eval('document.querySelector("[data-testid=git-graphic-view] .gf-graphic-tools select")?.value === "2"'),
      'changed unit should be selected')
    check(await cdp.eval(`(() => {
      const pane = document.querySelector('[data-testid=git-diff-pane]')
      pane.style.maxHeight = '270px'
      pane.style.maxWidth = '230px'
      const end = pane.querySelector('.gf-graphic-diff .gf-git-link-button')
      for (let parent = end.parentElement; parent; parent = parent.parentElement) {
        if (['auto', 'scroll'].includes(getComputedStyle(parent).overflowY)) parent.scrollTop = parent.scrollHeight
        if (parent === pane) break
      }
      const box = end.getBoundingClientRect()
      const drawingsFit = Array.from(pane.querySelectorAll('.gf-graphic-canvas svg')).every(svg => {
        const bounds = svg.getBoundingClientRect()
        return Array.from(svg.querySelectorAll('path')).every(path => {
          const ink = path.getBoundingClientRect()
          return ink.left >= bounds.left && ink.top >= bounds.top
            && ink.right <= bounds.right && ink.bottom <= bounds.bottom
        })
      })
      return end.contains(document.elementFromPoint(box.x + box.width / 2, box.y + box.height / 2))
        && pane.scrollWidth <= pane.clientWidth + 1 && drawingsFit
    })()`), 'bottom of graphic comparison is clipped in the narrow sidebar')
    await clickText('[data-testid=git-graphic-view] button', '叠加')
    const slider = side => '[data-testid=git-graphic-view] input[aria-label="' + side + '不透明度"]'
    const opacity = (scope, state) => cdp.eval(`getComputedStyle(document.querySelector(
      '[data-testid=${scope}] .kf-diff-${state}').parentElement).opacity`)
    const key = async (key, windowsVirtualKeyCode) => {
      for (const type of ['keyDown', 'keyUp'])
        await cdp.send('Input.dispatchKeyEvent', { type, key, code: key, windowsVirtualKeyCode })
    }
    for (const [side, state, other] of [['改前', 'removed', 'added'], ['改后', 'added', 'removed']]) {
      const originalOther = await opacity('git-graphic-view', other)
      check(await exists(slider(side)), 'missing opacity slider for ' + side)
      await cdp.eval('document.querySelector(' + JSON.stringify(slider(side)) + ').focus()')
      await key('Home', 36)
      await waitFor(async () => await opacity('git-graphic-view', state) === '0', 3000, side + ' hidden')
      check(await opacity('git-graphic-view', other) === originalOther, 'sliders must operate independently')
      await key('End', 35)
      await waitFor(async () => await opacity('git-graphic-view', state) === '1', 3000, side + ' opaque')
    }
    check(Number(await opacity('git-graphic-view', 'unchanged')) < 0.4, 'unchanged geometry competes with changes')
    check(await cdp.eval(`(() => {
      const pen = state => getComputedStyle(document.querySelector('[data-testid=git-graphic-view] .kf-diff-' + state + ' path'))
      return pen('removed').stroke !== pen('added').stroke && pen('removed').strokeDasharray !== 'none'
        && pen('added').strokeDasharray === 'none'
    })()`), 'changed outlines should differ by both color and line pattern')
    await key('ArrowLeft', 37)
    await waitFor(async () => await opacity('git-graphic-view', 'added') === '0.99', 3000, 'intermediate overlay opacity')
    await cdp.eval('document.querySelector("[data-testid=git-graphic-enlarge]").focus()')
    await click('[data-testid=git-graphic-enlarge]')
    await waitFor(() => exists('#app-modal-root [role=dialog] [data-testid=git-graphic-modal-view] svg'),
      5000, 'app-scoped graphic lightbox')
    check(await opacity('git-graphic-modal-view', 'added') === '0.99', 'expanded view lost overlay opacity')
    await cdp.send('Input.dispatchKeyEvent', { type: 'keyDown', key: 'Escape', code: 'Escape', windowsVirtualKeyCode: 27 })
    await cdp.send('Input.dispatchKeyEvent', { type: 'keyUp', key: 'Escape', code: 'Escape', windowsVirtualKeyCode: 27 })
    await waitFor(() => cdp.eval('document.activeElement?.dataset.testid === "git-graphic-enlarge"'),
      5000, 'focus returns after closing')
    await clickText('[data-testid=git-graphic-view] button', '查看文本差异')
    await waitFor(() => exists('[data-testid=git-worktree-file-patch]'), 15000, 'working tree patch fallback')
    await click('.gf-graphic-item-list button[title="Fresh.pretty/Slot.kicad_mod"]')
    await waitFor(() => exists('[data-testid=git-graphic-view] [data-layer-group=Drill]'),
      18000, 'new footprint with slot drill')
    await click('[data-testid=git-graphic-view] summary')
    await cdp.eval('Array.from(document.querySelectorAll("[data-testid=git-graphic-view] .gf-graphic-layers label"))' +
      '.find(label => label.textContent.trim() === "SilkS")?.querySelector("input")?.click()')
    await waitFor(() => exists('[data-testid=git-graphic-view] [data-layer-group=SilkS].kf-layer-hidden'),
      5000, 'layer switch toggles existing geometry')

    await click('[data-testid=git-tab-history]')
    await waitFor(() => exists('#gf-git-commit-' + merge), 15000, 'merge commit')
    await click('#gf-git-commit-' + merge)
    await waitFor(() => exists('.gf-git-parent-picker button'), 15000, 'merge parent controls')
    await clickText('[data-testid=git-commit-detail] button', '变更对象')
    await waitFor(() => cdp.eval('document.querySelector(".gf-graphic-item-list button")?.textContent.includes("Side")'),
      18000, 'first parent symbol')
    await click('.gf-git-parent-picker button:nth-of-type(2)')
    await waitFor(() => cdp.eval('document.querySelector(".gf-graphic-item-list button")?.textContent.includes("Main")'),
      18000, 'second parent symbol')
    await click('.gf-graphic-item-list button')
    await waitFor(() => exists('[data-testid=git-graphic-view] .kf-diff-added'), 18000, 'historical change overlay')
    check(await cdp.eval('document.querySelector(".gf-git-panel [data-testid=git-graphic-view]") !== null'),
      'graphic viewer is outside the primary sidebar')

    // Phase 7: Default Mode one-click Push + real AST merge + visual ConflictResolver E2E
    const bareRemote = path.join(root, 'collab-remote.git')
    execFileSync('git', ['init', '--bare', '-b', 'main', bareRemote], { env: { ...inherited, ...env }, windowsHide: true })
    const collabA = path.join(root, 'collab-a')
    const collabB = path.join(root, 'collab-b')
    mkdirSync(collabA)
    const symLib = (r1Val, c1Val) =>
      '(kicad_symbol_lib (version 20250827) (generator kicad_symbol_editor)\n' +
      `  (symbol "R1" (property "Value" "${r1Val}" (at 0 0 0)) (symbol "R1_0_1" (rectangle (start -1 -1) (end 1 1))))\n` +
      `  (symbol "C1" (property "Value" "${c1Val}" (at 0 0 0)) (symbol "C1_0_1" (circle (center 0 0) (radius 1))))\n)\n`
    const runGitIn = (cwd, ...args) => execFileSync('git', ['-C', cwd, ...args],
      { env: { ...inherited, ...env }, encoding: 'utf8', windowsHide: true }).trim()
    runGitIn(collabA, 'init', '-q', '-b', 'main')
    writeFileSync(path.join(collabA, 'Parts.kicad_sym'), symLib('10k', '100n'))
    runGitIn(collabA, 'add', '-A')
    runGitIn(collabA, 'commit', '-qm', 'base symbols')
    runGitIn(collabA, 'remote', 'add', 'origin', bareRemote)
    runGitIn(collabA, 'push', '-u', 'origin', 'main')
    execFileSync('git', ['clone', bareRemote, collabB], { env: { ...inherited, ...env }, windowsHide: true })
    writeFileSync(path.join(collabB, 'Parts.kicad_sym'), symLib('22k', '220n'))
    runGitIn(collabB, 'commit', '-qam', 'remote edits both R1 and C1')
    runGitIn(collabB, 'push', 'origin', 'main')
    // Local modifies ONLY R1 -> C1 will auto-merge via C++ AST merge while R1 enters ConflictResolver
    writeFileSync(path.join(collabA, 'Parts.kicad_sym'), symLib('47k', '100n'))
    const regCollab = await json(origin + '/api/component-libraries', {
      method: 'POST', headers: { 'content-type': 'application/json' },
      body: JSON.stringify({ action: 'add', name: 'Collab fixture', symbol_path: collabA, footprint_path: '' }),
    })
    check(regCollab.ok === true, 'collab library registration failed')
    await json(origin + '/api/plugin-config/com.kicad_forge.git_version', {
      method: 'POST', headers: { 'content-type': 'application/json' },
      body: JSON.stringify({ developerMode: false }),
    })
    const reloadT0 = Number(await cdp.eval('performance.timeOrigin'))
    await cdp.send('Page.reload')
    await waitFor(() => cdp.eval(`performance.timeOrigin !== ${reloadT0}`), 30000, 'collab reload')
    await waitFor(() => exists('.activitybar .nav-item[title="Git"]'), 20000, 'Git activity for conflict')
    await click('.activitybar .nav-item[title="Git"]')
    await waitFor(() => cdp.eval('Array.from(document.querySelectorAll("[data-testid=git-target] option")).some(' +
      'option => option.value === ' + JSON.stringify(collabA) + ')'), 15000, 'collab target option')
    await cdp.eval(`(() => {
      const field = document.querySelector("[data-testid=git-target]");
      const setter = Object.getOwnPropertyDescriptor(HTMLSelectElement.prototype, "value").set;
      setter.call(field, ${JSON.stringify(collabA)});
      field.dispatchEvent(new Event("change", { bubbles: true }));
    })()`)
    await waitFor(() => cdp.eval('Boolean(document.querySelector("[data-testid=git-push-primary]") && !document.querySelector("[data-testid=git-push-primary]").disabled && document.querySelector("[data-testid=git-changes]"))'),
      15000, 'Default mode push button idle with collab changes')
    await click('[data-testid=git-push-primary]')
    await waitFor(() => exists('[data-testid=git-conflict-resolver] [data-testid=git-conflict-item-R1]'),
      25000, 'ConflictResolver displays conflicting symbol R1')
    check(!await exists('[data-testid=git-conflict-item-C1]'), 'non-conflicting C1 must be auto-merged without user prompt')
    await waitFor(() => cdp.eval('document.querySelectorAll("[data-testid=git-conflict-graphic-view] .gf-graphic-canvas svg").length === 2'),
      20000, 'ConflictResolver SVG comparison for R1')
    await click('[data-testid=git-conflict-choose-theirs]')
    await waitFor(() => cdp.eval('document.querySelector("[data-testid=git-conflict-confirm]")?.disabled === false'),
      5000, 'confirm push activates once all conflicts selected')
    await click('[data-testid=git-conflict-confirm]')
    await waitFor(() => cdp.eval('document.querySelector("[data-testid=git-push-pipeline]")?.textContent.includes("推送完成") === true'),
      60000, 'one-click push finishes after conflict resolution')
    const mergedContent = runGitIn(collabA, 'show', 'HEAD:Parts.kicad_sym')
    check(mergedContent.includes('"R1"') && mergedContent.includes('"22k"'), 'merged R1 should keep cloud 22k')
    check(mergedContent.includes('"C1"') && mergedContent.includes('"220n"'), 'disjoint C1 should auto-merge cloud 220n')
    console.log('Git graphic diff: HTTP body limit, symbol and footprint, patch, lightbox, merge parents, and ConflictResolver passed')
  })
}

main().catch(error => { console.error(error); process.exitCode = 1 })
