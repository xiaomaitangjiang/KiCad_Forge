import { defineConfig } from 'vite'
import react, { reactCompilerPreset } from '@vitejs/plugin-react'
import babel from '@rolldown/plugin-babel'
import { fileURLToPath, URL } from 'node:url'

const here = (path) => fileURLToPath(new URL(path, import.meta.url))

// Build the host app, the prototype page and the shared runtime entries in one
// Rollup graph so React/SlotCore are emitted once into shared chunks.
export default defineConfig({
  plugins: [react(), babel({ presets: [reactCompilerPreset()] })],
  optimizeDeps: {
    include: [
      'use-sync-external-store/shim',
      'use-sync-external-store/shim/with-selector',
    ],
  },
  resolve: {
    alias: {
      '@kiforge/plugin-sdk': here('./packages/plugin-sdk/src/index.ts'),
    },
  },
  build: {
    rollupOptions: {
      // Runtime entries are imported by plugin bundles at runtime; their
      // exports must survive tree-shaking even though the host build does not
      // import every name itself.
      preserveEntrySignatures: 'strict',
      input: {
        main: here('./index.html'),
        prototype: here('./prototype/index.html'),
        'runtime/react': here('./src/runtime/react.ts'),
        'runtime/react-dom': here('./src/runtime/react-dom.ts'),
        'runtime/jsx-runtime': here('./src/runtime/jsx-runtime.ts'),
        'runtime/i18n': here('./src/runtime/i18n.ts'),
        'runtime/sdk': here('./src/runtime/sdk.ts'),
      },
      output: {
        entryFileNames: (chunk) =>
          chunk.name.startsWith('runtime/') ? `${chunk.name}.js` : 'assets/[name]-[hash].js',
        chunkFileNames: 'assets/[name]-[hash].js',
        assetFileNames: 'assets/[name]-[hash][extname]',
        manualChunks(id) {
          if (id.includes('packages/plugin-sdk')) return 'plugin-sdk'
          if (id.includes('dsh-client-ui-slots')) return 'slot-core'
          if (id.includes('node_modules/@base-ui') || id.includes('node_modules/@tanstack')) return 'ui-vendor'
          if (id.includes('node_modules/react-hook-form') || id.includes('node_modules/@hookform') || id.includes('node_modules/zod')) return 'forms-vendor'
          if (id.includes('node_modules/i18next') || id.includes('node_modules/react-i18next')) return 'i18n'
          if (id.includes('node_modules/react-dom')) return 'react-dom'
          if (id.includes('node_modules/react')) return 'react'
        },
      },
    },
  },
})
