// Win32 和 MacIntel 在其他架构上也可能出现，只用它们识别系统。
async function suggestDownload() {
  const ua = navigator.userAgentData
  const platform = ua?.platform || navigator.platform
  if (ua?.mobile || /Android|iPhone|iPad|iPod|CrOS/i.test(navigator.userAgent) ||
      (platform === 'MacIntel' && navigator.maxTouchPoints > 1)) return

  const os = /^win/i.test(platform) ? 'Windows' : /^mac/i.test(platform) ? 'macOS' :
    /^linux/i.test(platform) ? 'Linux' : null
  if (!os) return

  const systems = document.querySelector('#systems')
  const group = systems.querySelector(`[data-os="${os}"]`)
  systems.prepend(group)
  const picker = document.querySelector('#select')
  const label = picker.querySelector('span')
  const info = document.querySelector('#info')
  label.textContent = `下载 ${os} 版`
  info.textContent = { Windows: 'x64 · EXE / ZIP', macOS: 'Apple Silicon / Intel', Linux: 'x64 · DEB / tar.gz' }[os]

  if (!ua?.getHighEntropyValues) return
  let cpu
  try {
    cpu = await ua.getHighEntropyValues(['architecture', 'bitness'])
  } catch {
    return
  }
  const arm64 = cpu.architecture === 'arm' && cpu.bitness === '64'
  const x64 = cpu.architecture === 'x86' && cpu.bitness === '64'
  if (cpu.bitness === '32' || (arm64 && os !== 'macOS')) {
    label.textContent = '查看全部下载'
    info.textContent = (arm64 ? 'ARM64' : '32 位') + ' 暂无原生安装包'
    return
  }
  if (!x64 && !arm64) return
  if (os === 'Linux') {
    label.textContent = '下载 Linux x64 版'
    return
  }

  const mac = os === 'macOS'
  const target = arm64 ? 'macosx-arm64' : 'macosx-x86_64'
  const asset = group.querySelector(mac ? `[data-target="${target}"]` : 'a[href$=".exe"]')
  const direct = document.querySelector('#direct')
  direct.href = asset.href
  direct.querySelector('span').textContent = label.textContent
  direct.classList.toggle('macOS', mac)
  info.textContent = (mac ? asset.textContent + ' · DMG' : 'Windows x64') + ' · ' + asset.dataset.size
  direct.hidden = false
  picker.className = 'action secondary'
  label.textContent = '其他下载'
}

function bindDialog(link, dialog, onOpen) {
  if (!dialog.showModal) return
  link.addEventListener('click', event => {
    event.preventDefault()
    dialog.showModal()
    onOpen?.()
  })
  dialog.querySelector('.close').addEventListener('click', () => dialog.close())
  dialog.addEventListener('click', event => {
    if (event.target !== dialog) return
    const rect = dialog.getBoundingClientRect()
    if (event.clientX < rect.left || event.clientX > rect.right ||
        event.clientY < rect.top || event.clientY > rect.bottom) dialog.close()
  })
}

const packages = document.querySelector('#packages')
if (packages) {
  bindDialog(document.querySelector('#select'), packages)
  suggestDownload()
}

const zoom = document.querySelector('#zoom')
const viewer = zoom.querySelector('.viewer')
const image = viewer.querySelector('img')
bindDialog(document.querySelector('.preview'), zoom, () => {
  image.classList.remove('full')
  viewer.scrollTo(0, 0)
})
image.addEventListener('click', event => {
  const x = event.offsetX / image.clientWidth
  const y = event.offsetY / image.clientHeight
  image.classList.toggle('full')
  viewer.scrollTo(x * image.clientWidth - viewer.clientWidth / 2, y * image.clientHeight - viewer.clientHeight / 2)
})
