import { useEffect } from 'react'
import { QueryClientProvider } from '@tanstack/react-query'
import { startAppRuntime } from './app/bootstrap.ts'
import { queryClient } from './lib/queryClient.ts'
import AppTopBar from './app/AppTopBar.tsx'
import AppWorkbench from './app/AppWorkbench.tsx'
import AppModalHost from './app/AppModalHost.tsx'
import PluginModal from './app/PluginModal.tsx'
import { appPluginRuntime } from './plugin-host/app-host.ts'
import { useWorkbenchStore } from './stores/workbenchStore.ts'
import { OverlayProvider } from './workbench/overlay.tsx'
import './App.css'
import './ui/controls.css'
import './plugin-slots.css'

appPluginRuntime.setPluginModal?.(PluginModal)

export default function App() {
  const dark = useWorkbenchStore((s) => s.dark)

  useEffect(() => startAppRuntime(), [])

  return (
    <QueryClientProvider client={queryClient}>
      <OverlayProvider>
        <div className={dark ? 'app dark' : 'app'}>
          <div id="app-modal-root" />
          <AppTopBar />
          <div className="app-body">
            <AppWorkbench />
          </div>
          <AppModalHost />
        </div>
      </OverlayProvider>
    </QueryClientProvider>
  )
}
