# Example Plugins

三个示例位于本目录，只用于验收/演示，不随产品启用：

| 目录 | 作用 |
| --- | --- |
| `demo_supplier` | 前端服务提供者：`ctx.contracts.provide('demo.supplier','1.0.0', service)` |
| `demo_supply_page` | 视图提供者：注册 `demo.supply` 视图，声明子插槽 `demo.supply.tabs`，演示 config 默认值/样式 |
| `demo_supply_tab` | 第三方扩展：通过 `frontend.requires` 依赖 `demo.supplier`，向 `demo.supply.tabs` 注册页签 |

## 构建

```sh
npm ci --prefix webui
npm ci --prefix webui/packages/plugin-cli
node scripts/build_plugins.mjs
cd examples/plugins/demo_supplier
npm ci
npm run build          # 产出 dist/index.js
```

或一次构建全部：

```sh
node scripts/build_plugins.mjs
```

宿主预构建会独立判断 SDK/示例/首方前端是否过期；插件源码不是 `webui/dist` 的输入。

## 验收时加载

启动宿主时挂载示例父目录，也可以指定单个包含 manifest.json 的插件目录：

```sh
KiCad_Forge --dev-plugin-dir examples/plugins
```

在插件目录运行 `npm run dev`。前端发布成功后刷新工作台，清单变化后重启宿主。原 Python 入口文件的内容会在下次新动作执行时读取。
示例依赖 SDK/契约 `1.0.0`，engines 使用 `^1.0.0`。
