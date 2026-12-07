import { useEffect, useLayoutEffect, useMemo, useRef, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { asApiError, setLoadingCallback } from '../api.ts'
import { startDesktopSession } from '../lib/desktopSession.ts'
import { desktopEvents, watchDesktopData } from '../lib/desktopEvents.ts'
import { formatStatusCount } from '../lib/format.ts'
import { committedRefreshOutcome } from '../lib/typeMatching.ts'
import { appPluginRuntime } from '../plugin-host/app-host.ts'
import { recoverTasks } from '../plugin-host/task-recovery.ts'
import { serializeCenterState } from '../workbench/useCenterNavigation.ts'
import type { useMatchingRefresh } from '../hooks/useMatchingRefresh.ts'
import type { AppData } from './useAppData.ts'

export function useAppBootstrap(data: AppData, matching: ReturnType<typeof useMatchingRefresh>, toastMsg: (message: string) => void) {
  const { t, i18n } = useTranslation()
  const { status, loadStatusTracked, beginHeartbeatStatus, publishHeartbeatStatus } = data.counts
  const { loadLibraries, loadLibrariesTracked } = data.library
  const { loadSettings, configReady } = data.config
  const { compLibrariesReady, loadCompLibraries } = data.packages
  const { browser, editCoordinator, symbolPages, selected, search, targetLib, filter,
    issueFilter, currentSymbolQuery, loadSymbolsTracked, refreshSymbols } = data.list
  const { center, workbench, activeLib, viewEntries } = data
  // 心跳回调放进 ref：即使 useStatus 因模型重建换了函数身份，也不重启心跳会话。
  const heartbeatCallbacksRef = useRef({beginHeartbeatStatus, publishHeartbeatStatus})
  heartbeatCallbacksRef.current = { beginHeartbeatStatus, publishHeartbeatStatus }

  const layoutRecoveryNotified = useRef(false)

  // 损坏的布局快照已经按默认布局渲染；只提示一次，不写回。
  useEffect(() => {
    if (!workbench.recovered || layoutRecoveryNotified.current) return
    layoutRecoveryNotified.current = true
    toastMsg(t('workbench.layoutRecovered'))
  }, [workbench.recovered, toastMsg, t])

  const [loading, setLoading] = useState(false)
  const [pluginsReady, setPluginsReady] = useState(false)

  const pruneCenter = center.prune

  // 内置插件（LCSC/Git）只出现在左侧活动栏与主侧栏，不再注册 app.view。
  // 水合与插件发现完成后按当前 app.view 贡献清理页签：历史遗留的
  // view:git-details / view:lcsc-details 被移除，第三方插件页保持可用，
  // 不重置用户其余分组布局。
  useEffect(() => {
    if (!center.hydrated || !pluginsReady) return
    pruneCenter(viewEntries.map((entry) => entry.options.id))
  }, [center.hydrated, pluginsReady, pruneCenter, viewEntries])

  // 中心分组的水合/持久化：先等宿主布局就绪，再用同一份 v2 快照替换默认树。
  // 首次水合只记录基线，不把默认树写回，避免启动时覆盖用户已保存的分组。
  const centerSnapshot = useMemo(() => serializeCenterState(center), [center])
  const centerSnapshotRef = useRef<(typeof centerSnapshot) | null>(null)
  const hydrateCenter = center.hydrate
  const setCenterState = workbench.setCenterState
  useEffect(() => {
    if (!workbench.hydrated || center.hydrated) return
    hydrateCenter(workbench.layout.center)
  }, [workbench.hydrated, workbench.layout.center, center.hydrated, hydrateCenter])
  useEffect(() => {
    if (!center.hydrated) return
    if (centerSnapshotRef.current === null) {
      centerSnapshotRef.current = centerSnapshot
      return
    }
    if (centerSnapshotRef.current === centerSnapshot) return
    centerSnapshotRef.current = centerSnapshot
    setCenterState(center)
  }, [center.hydrated, centerSnapshot, setCenterState, center])

  useEffect(() => { setLoadingCallback(setLoading); return () => setLoadingCallback(null) }, [])

  // Workspace bootstrap: config (active workspace) + component library list
  // load once on mount — both hooks are lazy otherwise (SettingsModal-only)
  useEffect(() => { loadSettings(); loadCompLibraries() }, []) // eslint-disable-line react-hooks/exhaustive-deps

  // 刷新归属里要比较的实时上下文。工作区/中心页变化由下面的 effect 推进代次；
  // 渲染时同步 ref，网络回调即使赶在 effect 前也能看到最新值。
  editCoordinator.setView(activeLib, `${center.activeGroupId}:${center.active}`)
  useLayoutEffect(() => {
    browser.setQuery({ component_library_id: activeLib }, { silent: true })
  }, [activeLib, browser])
  useEffect(() => {
    editCoordinator.mark('query')
  }, [activeLib, center.activeGroupId, center.active, editCoordinator])

  useEffect(() => {
    if (configReady && compLibrariesReady) void symbolPages.ensure(currentSymbolQuery())
  }, [activeLib, configReady, compLibrariesReady, currentSymbolQuery, filter, issueFilter, search, symbolPages, targetLib])

  // Frontend plugins and the legacy manifest adapter share the same outlets.
  useEffect(() => {
    const requirePublished = async (read: Promise<unknown>, source: string) => {
      const outcome = committedRefreshOutcome(await Promise.allSettled([read]), [source])
      if (outcome.status !== 'published') {
        throw new Error(outcome.details[0]?.error || `Refresh ${source} ${outcome.status}`)
      }
    }
    appPluginRuntime.setRefresh({
      symbols: () => {
        return requirePublished(loadSymbolsTracked(), 'symbols')
      },
      libraries: () => requirePublished(loadLibrariesTracked(), 'libraries'),
      status: () => requirePublished(loadStatusTracked(), 'status'),
    })
  }, [loadSymbolsTracked, loadLibrariesTracked, loadStatusTracked])

  useEffect(() => {
    appPluginRuntime.setScope({
      workspaceId: activeLib || null,
      selectedSymbolId: selected?.id ?? null,
      libraryFilterId: targetLib || null,
    })
  }, [activeLib, selected, targetLib])

  useEffect(() => {
    let alive = true
    appPluginRuntime.start().then(() => {
      if (alive) setPluginsReady(true)
    }).catch((error: unknown) => {
      appPluginRuntime.host.diagnostics.push({
        code: 'app/plugin-load-failed',
        severity: 'error',
        message: asApiError(error).message,
      })
    })
    return () => { alive = false }
  }, [])

  // 刷新后首次打开底部面板时恢复宿主仍在执行/已结束的任务。只读一次插件列表，
  // 不重建任务、不扫描全部插件；终态作为摘要，非终态交给同一任务的观察适配器。
  useEffect(() => {
    if (!pluginsReady || !workbench.layout.bottomPanel.visible) return
    const pluginIds = appPluginRuntime.loader.getSnapshot()
      .filter(plugin => plugin.enabled)
      .map(plugin => plugin.id)
    void recoverTasks(pluginIds)
  }, [pluginsReady, workbench.layout.bottomPanel.visible])

  const dataReadyRef = useRef({ configReady: false, compLibrariesReady: false })
  dataReadyRef.current = { configReady, compLibrariesReady }

  useEffect(() => desktopEvents.start(), [])

  useEffect(() => {
    const watch = watchDesktopData({
    canRead: matching.canRead,
    readStatus: loadStatusTracked,
    refreshLibraries: loadLibraries,
    syncData(version) {
      const current = symbolPages.getSnapshot()
      const { configReady: cfgReady, compLibrariesReady: compReady } = dataReadyRef.current
      if (!cfgReady || !compReady || current.loading
          || editCoordinator.getSnapshot()?.status === 'refreshing') return false
      const visible = current.version
      if (!visible || visible.instance_id !== version.instance_id || visible.data_revision < version.data_revision) {
        void refreshSymbols()
      }
      return true
    },
    })
    const detach = matching.attachWatch(watch)
    return () => { detach(); watch() }
  }, [matching, editCoordinator, loadLibraries, loadStatusTracked, refreshSymbols, symbolPages])

  // Keep the 1s heartbeat until the Linux and macOS external-browser sessions
  // pass the same lifecycle acceptance as WebView2 and headless mode.
  useEffect(() => {
    const session = startDesktopSession({
      fetchFn: fetch,
      setTimer: setTimeout,
      clearTimer: clearTimeout,
      statusUrl: '/api/status',
      issueStatusToken: () => heartbeatCallbacksRef.current?.beginHeartbeatStatus(),
      onStatus: (event) => heartbeatCallbacksRef.current?.publishHeartbeatStatus(event),
    })
    return () => session.stop()
  }, [])
  // 全库统计与当前筛选结果分开：只有完整合法计数才显示数字，未知用 …，过期保留旧数字并说明。
  const libraryStatsKnown = status.known === true
  const formattedSymbolTotal = formatStatusCount(status, 'symbols', i18n.language)
  const formattedFootprintTotal = formatStatusCount(status, 'footprints', i18n.language)
  const libraryStatsText = t('toolbar.symbolsFootprints', {
    symbols: formattedSymbolTotal,
    footprints: formattedFootprintTotal,
  })
  const libraryTotalsText = t('status.libraryTotals', {
    symbols: formattedSymbolTotal,
    footprints: formattedFootprintTotal,
  })
  const libraryStatsNotice = !libraryStatsKnown
    ? t('app.loadingSymbols')
    : (status.stale
      ? (status.reason === 'error' && status.error
        ? t('status.loadFailed', { error: status.error })
        : t('lcsc.refreshReason.status'))
      : '')
  return { loading, formattedSymbolTotal, libraryStatsText, libraryStatsNotice, libraryTotalsText }
}
