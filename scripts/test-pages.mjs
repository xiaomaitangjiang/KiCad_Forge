import {spawn} from 'node:child_process'
import {mkdtempSync, writeFileSync} from 'node:fs'
import {tmpdir} from 'node:os'
import assert from 'node:assert/strict'
import {once} from 'node:events'

const browser = spawn(process.env.CHROME || (process.platform === 'win32' ? 'C:/Program Files/Google/Chrome/Application/chrome.exe' : 'google-chrome'),
  ['--headless','--remote-debugging-port=0','--no-first-run','--user-data-dir='+mkdtempSync(tmpdir()+'/winnow-')],{windowsHide:true})
try {
  let endpoint
  for await (const line of browser.stderr) {
    endpoint = String(line).match(/ws:\/\/[^\s]+/)?.[0]
    if (endpoint) break
  }
  const [page] = await (await fetch('http://'+new URL(endpoint).host+'/json/list')).json()
  const ws = new WebSocket(page.webSocketDebuggerUrl)
  await once(ws,'open')
  let id=0
  async function send(method,params={}) {
    ws.send(JSON.stringify({id:++id,method,params}))
    while(true){
      const msg=JSON.parse((await once(ws,'message'))[0].data)
      if(msg.id===id){assert(!msg.error,JSON.stringify(msg.error));return msg.result}
    }
  }
  async function evaluate(expression){
    const {result,exceptionDetails}=await send('Runtime.evaluate',{expression,returnByValue:true,awaitPromise:true})
    assert(!exceptionDetails,JSON.stringify(exceptionDetails))
    return result.value
  }
  await send('Page.enable')
  await send('Page.navigate',{url:process.argv[2] || new URL('../build/pages/index.html',import.meta.url).href})
  async function waitForPage(selector){
    const deadline=Date.now()+15000
    while(!await evaluate(`document.readyState==='complete' && !!document.querySelector('${selector}')`)){
      assert(Date.now()<deadline, 'Page did not load: '+selector)
      await new Promise(r=>setTimeout(r,100))
    }
    await evaluate("Promise.all([...document.images].map(i=>i.decode()))")
    assert(await evaluate('document.documentElement.scrollWidth <= document.documentElement.clientWidth'))
  }
  for(const width of [1440,851,390,320]){
    await send('Emulation.setDeviceMetricsOverride',{width,height:900,deviceScaleFactor:1,mobile:false})
    await waitForPage('#download')
    const count = await evaluate("document.querySelectorAll('#download article a').length")
    assert.equal(count,process.env.NO_RELEASE ? 0 : 6)
    if (count) {
      await evaluate("document.querySelector('.actions a[href^=releases]').click()")
      await waitForPage('.guide time')
      assert(await evaluate("location.pathname.endsWith('/releases.html')"))
      await evaluate("document.querySelector('nav .brand').click()")
      await waitForPage('#download')
    }
    assert(await evaluate("!document.querySelector('#start, .guide')"))
    await evaluate("document.querySelector('nav a[href=\"guide.html\"]').click()")
    await waitForPage('.guide')
    assert(await evaluate("location.pathname.endsWith('/guide.html') && !document.querySelector('#download')"))
    assert.equal(await evaluate("new Set([...document.querySelectorAll('.guide img')].map(i=>i.src)).size"),14)
    if(process.env.PREVIEW && [1440,390].includes(width)){
      const {data}=await send('Page.captureScreenshot',{format:'png'})
      writeFileSync('docs/AgentDocs/guide-'+width+'.png',Buffer.from(data,'base64'))
    }
    assert(await evaluate("Array.from(document.querySelectorAll('.guide img')).every(img=>img.closest('a')?.href===img.src)"))
    for(const target of ['library','find','lcsc','verify','git','remote']){
      await evaluate(`document.querySelector('.contents a[href="#${target}"]').click()`)
      assert(await evaluate(`location.hash==='#${target}' && document.getElementById('${target}').getBoundingClientRect().top<innerHeight`))
    }
    assert.equal(await evaluate("document.querySelectorAll('#remote img').length"),4)
    assert.equal(await evaluate("document.querySelector('.guide a[href*=usage-notes]').textContent"),'免责声明')
    assert.equal(await evaluate("document.querySelectorAll('#git img').length"),4)
    await evaluate("document.querySelector('nav a[href*=download]').click()")
    await waitForPage('#download')
    console.log(width,'OK')
  }
  ws.close()
} finally {browser.kill()}
