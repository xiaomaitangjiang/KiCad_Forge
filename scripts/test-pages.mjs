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
  const home=process.argv[2] || new URL('../build/pages/index.html',import.meta.url).href
  await send('Page.navigate',{url:home})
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
    const count = await evaluate("document.querySelectorAll('#systems a').length")
    assert.equal(count,process.env.NO_RELEASE ? 0 : 6)
    await evaluate("document.querySelector('.preview').click()")
    await waitForPage('#zoom[open]')
    assert(await evaluate("document.querySelector('#zoom img').naturalWidth>0"))
    await evaluate("document.querySelector('#zoom .close').click()")
    if (count) {
      await evaluate("document.querySelector('#select').click()")
      await waitForPage('#packages[open]')
      assert(await evaluate("document.querySelector('#packages').scrollWidth<=document.querySelector('#packages').clientWidth"))
      await evaluate("document.querySelector('#packages .close').click()")
      assert(await evaluate("!document.querySelector('dialog[open]')"))
      await evaluate("document.querySelector('nav a[href^=releases]').click()")
      await waitForPage('.guide time')
      assert(await evaluate("location.pathname.endsWith('/releases.html')"))
      await evaluate("document.querySelector('header .brand').click()")
      await waitForPage('#download')
    }
    if (!count) assert(await evaluate("!document.querySelector('#select, #direct') && document.querySelector('#download a').href.endsWith('/releases')"))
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
  if (!process.env.NO_RELEASE) {
    const cases = [
      // 系统、架构、位数、直链目标、可见提示。未匹配时必须保留手动选择。
      ['Windows','x86','64','mingw-x86_64','Windows x64'],
      ['macOS','arm','64','macosx-arm64','Apple Silicon'],
      ['macOS','x86','64','macosx-x86_64','Intel'],
      ['Linux','x86','64',null,'DEB'],
      ['macOS','','',null,'Apple Silicon / Intel'],
      ['Windows','x86','',null,'EXE / ZIP'],
      ['Windows','arm','64',null,'ARM64'],
      ['Linux','arm','64',null,'ARM64'],
      ['Windows','x86','32',null,'32 位'],
      ['Android','arm','64',null,'Windows / macOS / Linux'],
      ['Unknown','','',null,'Windows / macOS / Linux']
    ]
    for(const [os,architecture,bitness,target,hint] of cases){
      await send('Emulation.setUserAgentOverride',{
        userAgent:'Mozilla/5.0 ('+os+')',platform:os,
        userAgentMetadata:{platform:os,platformVersion:'1',architecture,bitness,model:'',mobile:os==='Android'}
      })
      await send('Page.navigate',{url:home})
      await waitForPage('#download')
      const result=await evaluate(`(async()=>{
        const info=document.querySelector('#info')
        const end=performance.now()+3000
        while(!info.innerText.includes('${hint}') && performance.now()<end)
          await new Promise(resolve=>setTimeout(resolve,30))
        const direct=document.querySelector('#direct')
        document.querySelector('#select').click()
        return {
          info:info.innerText, url:direct.hidden?null:direct.href,
          first:document.querySelector('#systems h3').innerText,
          urls:Array.from(document.querySelectorAll('dialog[open] #systems a'),a=>a.href)
        }
      })()`)
      assert(result.info.includes(hint),JSON.stringify({os,architecture,bitness,result}))
      assert.equal(result.urls.length,6)
      if(!['Unknown','Android'].includes(os)) assert(result.first.startsWith(os))
      if(target){
        const ext=os==='Windows'?'exe':'dmg'
        const asset=result.urls.find(url=>url.includes('KiCad_Forge-'+target+'-') && url.endsWith('.'+ext))
        assert(asset && result.url===asset)
        assert(result.info.includes('MB'))
      } else assert.equal(result.url,null)
    }
    console.log(cases.length,'download scenarios OK')
  }
  ws.close()
} finally {browser.kill()}
