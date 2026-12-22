import Icon from '../ui/Icon.tsx'
import AboutModal from './topbar/AboutModal.tsx'
import UpdateAvailableModal from './topbar/UpdateAvailableModal.tsx'
import { useNativeWindow } from './topbar/useNativeWindow.ts'
import type { WorkbenchController } from '../stores/workbenchStore.ts'
import { notify } from '../stores/dialogStore.ts'
import type { AppInfo } from '../models/workspace.ts'
import { asApiError } from '../api.ts'
import { useEffect, useRef, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { api } from '../api.ts'
import { Menu } from '../ui/Menu.tsx'
import { getOverlayPortalContainer } from '../ui/portal.ts'
import { compareVersions, normalizeVersion } from '../lib/version.ts'
import { editingRuntime } from '../editing/runtime.ts'
import { shortcutLabel } from '../editing/command-service.ts'
import { REASON_KEYS } from '../editing/reasons.ts'
interface MenuItem {
  id: string; label?: string; shortcut?: string; reason?: string; separator?: boolean
  disabled?: boolean; checked?: boolean; run?(): void
}

const HOMEPAGE = 'https://github.com/xiaomaitangjiang/KiCad_Forge'
const LATEST_RELEASE_API = 'https://api.github.com/repos/xiaomaitangjiang/KiCad_Forge/releases/latest'
const UPDATE_CHECK_TIMEOUT_MS = 8000

const EMPTY_STATES = {
  copy: { disabled: true, reason: 'noTarget' },
  cut: { disabled: true, reason: 'noTarget' },
  paste: { disabled: true, reason: 'noTarget' },
  selectAll: { disabled: true, reason: 'noTarget' },
  undo: { disabled: true, reason: 'noTarget' },
  redo: { disabled: true, reason: 'noTarget' },
}

/// 顶栏：KIFORGE 字标 + 编辑/帮助/关于菜单。
/// 编辑命令统一交给 editingRuntime：菜单打开前冻结目标与选区，
/// 快捷键、菜单、对象列表右键共用同一份可用状态（ED-001/002/003）。
export default function TopBar({ toastMsg = notify, controller = null, editScopeKey = '' }: {toastMsg?(message: string): void; controller?: Pick<WorkbenchController, 'layout' | 'saveState' | 'togglePrimarySidebar' | 'toggleAuxiliarySidebar' | 'toggleBottomPanel' | 'toggleCompactRows' | 'resetLayout' | 'retrySave'> | null; editScopeKey?: string}) {
  const { t, i18n } = useTranslation()
  const [menu, setMenu] = useState<{ id: string; scope: string; opener: HTMLElement | null; target: ReturnType<typeof editingRuntime.freeze> } | null>(null)
  if (menu && menu.scope !== editScopeKey) setMenu(null)
  const openMenu = menu?.id ?? null
  const frozenEdit = menu?.target ?? null
  const [about, setAbout] = useState<{ opener: HTMLElement | null } | null>(null)
  const [appInfo, setAppInfo] = useState<AppInfo | null>(null)
  const [checkingUpdates, setCheckingUpdates] = useState(false)
  const checkingUpdatesRef = useRef(false)
  const mountedRef = useRef(true)
  const updateNoticeSeqRef = useRef(0)
  const updateAbortRef = useRef<AbortController | null>(null)
  const [updateNotice, setUpdateNotice] = useState<{ id: number; opener: HTMLElement | null; version: string; releaseUrl: string } | null>(null)
  const { nativeWindow, maximized, windowAction, onTopbarPointerDown } = useNativeWindow()

  useEffect(() => {
    mountedRef.current = true
    return () => {
      mountedRef.current = false
      updateAbortRef.current?.abort()
      updateAbortRef.current = null
    }
  }, [])

  function closeUpdateNotice(noticeId: number) {
    setUpdateNotice((current) => (current?.id === noticeId ? null : current))
  }

  async function loadAppInfo() {
    if (appInfo) return appInfo
    const info = await api.appInfo()
    if (mountedRef.current) setAppInfo(info)
    return info
  }

  async function openLogs() {
    try {
      const result = await api.openLogDir()
      if (!result?.ok) throw new Error(result?.error || t('topbar.failedUnknown'))
    } catch (cause) {
      const error = asApiError(cause)
      toastMsg(t('topbar.openLogsFailed', { error: error.message }))
    }
  }

  async function openHomepage() {
    try {
      const result = await api.openUrl(HOMEPAGE)
      if (!result?.ok) throw new Error(result?.error || t('topbar.failedUnknown'))
    } catch (cause) {
      const error = asApiError(cause)
      toastMsg(t('topbar.openHomepageFailed', { error: error.message }))
    }
  }

  async function checkUpdates() {
    if (checkingUpdatesRef.current) return
    checkingUpdatesRef.current = true
    setCheckingUpdates(true)
    const opener = menu?.opener ?? (typeof document !== 'undefined' && document.activeElement instanceof HTMLElement
      ? document.activeElement
      : null)
    setUpdateNotice(null)
    let timeoutId: ReturnType<typeof setTimeout> | null = null
    let controller: AbortController | null = null
    try {
      const info = await loadAppInfo()
      if (!mountedRef.current) return
      if (!info?.version || !normalizeVersion(info.version))
        throw new Error(i18n.t('topbar.versionUnknown'))
      controller = new AbortController()
      updateAbortRef.current = controller
      timeoutId = setTimeout(() => {
        controller?.abort(new DOMException('The operation was aborted due to timeout', 'TimeoutError'))
      }, UPDATE_CHECK_TIMEOUT_MS)
      const response = await fetch(LATEST_RELEASE_API, {
        headers: { Accept: 'application/vnd.github+json' },
        signal: controller.signal,
      })
      if (!mountedRef.current) return
      if (!response.ok) throw new Error('HTTP ' + response.status)
      const release = await response.json()
      if (!mountedRef.current) return
      const latest = String(release?.tag_name || '').trim()
      if (!normalizeVersion(latest)) throw new Error(i18n.t('topbar.invalidRelease'))
      if (compareVersions(latest, info.version) > 0) {
        updateNoticeSeqRef.current += 1
        setUpdateNotice({
          id: updateNoticeSeqRef.current,
          opener,
          version: latest,
          releaseUrl: `${HOMEPAGE}/releases/tag/${encodeURIComponent(latest)}`,
        })
      } else {
        toastMsg(i18n.t('topbar.upToDate'))
      }
    } catch (cause) {
      if (!mountedRef.current) return
      const error = asApiError(cause)
      // 网络层失败（断网/超时/代理拦截）给一句用户能读懂的提示，不再抛
      // "Failed to fetch" 这类裸错误；HTTP 状态与版本解析问题保留原始信息。
      const name = error?.name || ''
      const message = String(error?.message || error || '')
      const networkFailure = error?.kind === 'network' || name === 'TimeoutError'
        || /Failed to fetch|NetworkError|Load failed|timed out|timeout/i.test(message)
      toastMsg(i18n.t('topbar.updateFailed', {
        error: networkFailure ? i18n.t('topbar.updateNetworkFailed') : message,
      }))
    } finally {
      if (timeoutId !== null) clearTimeout(timeoutId)
      if (controller && updateAbortRef.current === controller) updateAbortRef.current = null
      checkingUpdatesRef.current = false
      if (mountedRef.current) setCheckingUpdates(false)
    }
  }

  /**
   * 打开菜单前冻结当前上下文：点击按钮会把焦点移走，冻结后命令仍作用于
   * 原来的输入框/对象列表（ED-002）。对象列表没有文本目标时同样会冻结。
   */
  function freezeForMenu() {
    if (typeof document !== 'undefined' && document.activeElement) {
      editingRuntime.rememberTextTarget(document.activeElement)
    }
    return editingRuntime.freeze()
  }

  function handleMenuOpenChange(menuId: string, nextOpen: boolean) {
    if (nextOpen) {
      const opener = document.activeElement instanceof HTMLElement ? document.activeElement : null
      setMenu({ id: menuId, scope: editScopeKey, opener, target: freezeForMenu() })
    } else if (openMenu === menuId) {
      setMenu(null)
    }
  }

  const editStates = openMenu === 'edit' && frozenEdit
    ? editingRuntime.getStates(frozenEdit)
    : EMPTY_STATES
  const editObjects = frozenEdit?.objects || null

  const reasonText = (state: {disabled: boolean; reason?: string | null}) => (state.disabled && state.reason
    ? t(REASON_KEYS[state.reason] || 'topbar.editNoTarget')
    : undefined)

  function editLabel(commandId: string) {
    if (commandId === 'undo' && editObjects?.history?.undoLabel) {
      return t('topbar.undoWith', { action: editObjects.history.undoLabel })
    }
    if (commandId === 'redo' && editObjects?.history?.redoLabel) {
      return t('topbar.redoWith', { action: editObjects.history.redoLabel })
    }
    return t('topbar.' + commandId)
  }

  function runCommand(commandId: string) {
    const frozen = frozenEdit
    setMenu(null)
    editingRuntime.execute(commandId, frozen).catch((error) => {
      toastMsg(error?.message || t('topbar.failedUnknown'))
    })
  }

  const editItems = [
    { id: 'copy', label: editLabel('copy'), shortcut: shortcutLabel('copy', editingRuntime.platform()),
      disabled: editStates.copy.disabled, reason: reasonText(editStates.copy) },
    { id: 'cut', label: editLabel('cut'), shortcut: shortcutLabel('cut', editingRuntime.platform()),
      disabled: editStates.cut.disabled, reason: reasonText(editStates.cut) },
    { id: 'paste', label: editLabel('paste'), shortcut: shortcutLabel('paste', editingRuntime.platform()),
      disabled: editStates.paste.disabled, reason: reasonText(editStates.paste) },
    { id: 'selectAll', label: editLabel('selectAll'), shortcut: shortcutLabel('selectAll', editingRuntime.platform()),
      disabled: editStates.selectAll.disabled, reason: reasonText(editStates.selectAll) },
    { id: 'undo', label: editLabel('undo'), shortcut: shortcutLabel('undo', editingRuntime.platform()),
      disabled: editStates.undo.disabled, reason: reasonText(editStates.undo) },
    { id: 'redo', label: editLabel('redo'), shortcut: shortcutLabel('redo', editingRuntime.platform()),
      disabled: editStates.redo.disabled, reason: reasonText(editStates.redo) },
  ].map((item) => ({ ...item, run: () => runCommand(item.id) }))

  const menus: {id: string; label: string; items: MenuItem[]}[] = [
    { id: 'edit', label: t('topbar.edit'), items: editItems },
    ...(controller ? [{
      id: 'view',
      label: t('topbar.view'),
      items: [
        { id: 'primarySidebar', label: t('topbar.primarySidebar'), shortcut: 'Ctrl+B',
          checked: Boolean(controller.layout.primarySidebar.visible), run: controller.togglePrimarySidebar },
        { id: 'auxiliarySidebar', label: t('topbar.auxiliarySidebar'), shortcut: 'Ctrl+Alt+B',
          checked: Boolean(controller.layout.auxiliarySidebar.visible), run: controller.toggleAuxiliarySidebar },
        { id: 'bottomPanel', label: t('topbar.bottomPanel'), shortcut: 'Ctrl+J',
          checked: Boolean(controller.layout.bottomPanel.visible), run: controller.toggleBottomPanel },
        { id: 'compactRows', label: t('topbar.compactRows'),
          checked: Boolean(controller.layout.compactRows), run: controller.toggleCompactRows },
        { id: 'view-separator', separator: true },
        { id: 'resetLayout', label: t('topbar.resetLayout'), run: controller.resetLayout },
        ...(controller.saveState === 'error' ? [{
          id: 'retrySave', label: t('topbar.retrySave'), run: controller.retrySave,
        }] : []),
      ],
    }] : []),
    {
      id: 'help',
      label: t('topbar.help'),
      items: [
        { id: 'openLogs', label: t('topbar.openLogs'), run: openLogs },
        { id: 'help-separator', separator: true },
        { id: 'aboutApp', label: t('topbar.aboutApp'), run: () => {
          setAbout({ opener: menu?.opener ?? null })
          loadAppInfo().catch(() => {})
        } },
        { id: 'homepage', label: t('topbar.homepage'), run: openHomepage },
        { id: 'checkUpdates', label: t('topbar.checkUpdates'), disabled: checkingUpdates, run: checkUpdates },
      ],
    },
  ]

  function activate(item: MenuItem) {
    setMenu(null)
    Promise.resolve(item.run?.()).catch((error) => toastMsg(error.message))
  }

  return (
    <>
      <header className="topbar" onPointerDown={onTopbarPointerDown}>
        <img className="topbar-logo" src="/kiforge-wordmark.png" alt="KiCad Forge" />
        <nav className="topbar-nav">
          {menus.map((menu) => (
            <div className="topbar-menu" key={menu.id}>
              <Menu.Root
                open={openMenu === menu.id}
                modal={false}
                onOpenChange={(nextOpen) => handleMenuOpenChange(menu.id, nextOpen)}
              >
                <Menu.Trigger
                  className="topbar-trigger"
                  onFocus={menu.id === 'edit' ? () => editingRuntime.rememberTextTarget(document.activeElement) : undefined}
                  onPointerDown={menu.id === 'edit' ? () => editingRuntime.rememberTextTarget(document.activeElement) : undefined}
                >
                  {menu.label}
                </Menu.Trigger>
                <Menu.Portal container={getOverlayPortalContainer()}>
                  <Menu.Positioner align="start" sideOffset={4} style={{ zIndex: 300 }}>
                    <Menu.Popup className="topbar-dropdown">
                      {menu.items.map((item) => (
                        item.separator ? (
                          <Menu.Separator className="topbar-separator" key={item.id} />
                        ) : (
                          <Menu.Item
                            key={item.id}
                            nativeButton
                            render={<button type="button" />}
                            className="topbar-item"
                            disabled={Boolean(item.disabled)}
                            title={item.reason}
                            aria-checked={item.checked === undefined ? undefined : Boolean(item.checked)}
                            onClick={() => activate(item)}
                          >
                            {item.checked === undefined ? null : (
                              <span className="topbar-check" aria-hidden="true">{item.checked ? '✓' : ''}</span>
                            )}
                            <span>{item.label}</span>
                            {item.shortcut ? <span className="topbar-shortcut">{item.shortcut}</span> : null}
                          </Menu.Item>
                        )
                      ))}
                    </Menu.Popup>
                  </Menu.Positioner>
                </Menu.Portal>
              </Menu.Root>
            </div>
          ))}
        </nav>
        {nativeWindow ? (
          <div className="topbar-controls">
            <button type="button" className="topbar-control"
              title={t('topbar.minimize')} aria-label={t('topbar.minimize')}
              onClick={() => windowAction('minimize')}>{<Icon name="windowMinimize" viewBox="0 0 10 10" strokeWidth={1.2} />}</button>
            <button type="button" className="topbar-control"
              title={maximized ? t('topbar.restore') : t('topbar.maximize')}
              aria-label={maximized ? t('topbar.restore') : t('topbar.maximize')}
              onClick={() => windowAction('maximize')}>
              {maximized ? <Icon name="windowRestore" viewBox="0 0 10 10" strokeWidth={1.2} /> : <Icon name="windowMaximize" viewBox="0 0 10 10" strokeWidth={1.2} />}
            </button>
            <button type="button" className="topbar-control topbar-close"
              title={t('topbar.closeWindow')} aria-label={t('topbar.closeWindow')}
              onClick={() => windowAction('close')}>{<Icon name="windowClose" viewBox="0 0 10 10" strokeWidth={1.2} />}</button>
          </div>
        ) : null}
      </header>

      {about ? (
        <AboutModal
          opener={about.opener}
          appInfo={appInfo}
          onClose={() => setAbout(null)}
          onEscape={() => openMenu ? setMenu(null) : setAbout(null)}
          openHomepage={openHomepage}
        />
      ) : null}
      {updateNotice ? (
        <UpdateAvailableModal
          key={updateNotice.id}
          opener={updateNotice.opener}
          version={updateNotice.version}
          releaseUrl={updateNotice.releaseUrl}
          onClose={() => closeUpdateNotice(updateNotice.id)}
          onEscape={() => openMenu ? setMenu(null) : closeUpdateNotice(updateNotice.id)}
        />
      ) : null}
    </>
  )
}
