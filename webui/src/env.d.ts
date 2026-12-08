/// <reference types="vite/client" />

declare global {
  interface Window {
    kforge_window?(action: string): Promise<{maximized?: boolean}>
  }
  var __KF_RUNTIME__: {
    React: typeof import('react')
    ReactDOM: typeof import('react-dom')
    SDK: typeof import('@kiforge/plugin-sdk')
    SlotCore: typeof import('@deepseek-ai/dsh-client-ui-slots').SlotCore
    version: string
  } | undefined
  var __KF_APP_RUNTIME__: typeof import('./plugin-host/app-host.ts').appPluginRuntime | undefined
}

export {}
