export default {
  apply(ctx) {
    globalThis.__pluginConfigSeen = ctx.config.getSnapshot()
    ctx.config.subscribe(config => { globalThis.__pluginConfigSeen = config })
    ctx.slots.register({ name: 'settings.section', kind: 'list' },
      { id: 'custom', render: () => 'custom plugin settings' })
  },
}
