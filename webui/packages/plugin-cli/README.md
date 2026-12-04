# @kiforge/plugin-cli

在插件前端项目中安装此开发依赖，通过 npm scripts 运行 `kiforge-plugin typecheck`、`kiforge-plugin build` 或 `kiforge-plugin dev`。tsconfig 继承 `@kiforge/plugin-cli/tsconfig.base.json`，项目声明 `@types/react` 和 `@kiforge/plugin-sdk`。

默认入口为 src/index.tsx 或 src/index.ts，产物位于 dist。manifest 的 frontend.root 指向该目录，entry 为 index.js；引入样式时声明 styles 为 ["style.css"]。React、ReactDOM、JSX runtime、react-i18next 与 SDK 由宿主提供。

## 从本地制品开始

使用 Node.js 22.13 或更高版本。将两个 tgz 放在插件项目根目录，配置 package.json：

```json
{
  "private": true,
  "type": "module",
  "scripts": {
    "typecheck": "kiforge-plugin typecheck",
    "build": "kiforge-plugin build",
    "dev": "kiforge-plugin dev"
  },
  "dependencies": { "@kiforge/plugin-sdk": "file:kiforge-plugin-sdk-1.2.0.tgz" },
  "devDependencies": {
    "@kiforge/plugin-cli": "file:kiforge-plugin-cli-0.1.0.tgz",
    "@types/react": "19.2.17"
  }
}
```

tsconfig.json 使用 `{"extends":"@kiforge/plugin-cli/tsconfig.base.json","include":["src"]}`。在 src/index.tsx 导出插件定义，按需引入 CSS，并声明 manifest.json：

```json
{
  "manifestVersion": 2,
  "id": "example.hello",
  "name": "Hello",
  "version": "1.0.0",
  "frontend": { "root": "dist", "entry": "index.js", "styles": ["style.css"] }
}
```

首次运行 `npm install` 生成锁文件，以后使用 `npm ci`。运行 `npm run build -- --typecheck` 后，以 `KiCad_Forge --dev-plugin-dir <插件根目录>` 启动宿主。在插件目录运行 `npm run dev`，看到 Published 后刷新工作台。修改 manifest 后重启宿主。
