# 官网维护

[官网](https://xiaomaitangjiang.github.io/KiCad_Forge/)使用 main 的 site 模板。首页、快速上手和更新日志分别是 index.html、guide.html 和 releases.html。网页本身无需 GitHub API 或令牌。

## 维护内容

- 首页编辑 site/index.tmpl，下载区见 site/downloads.tmpl，公共导航见 site/layout.tmpl。版本与日期取 GitHub 最新正式发布。更新日志按发布时间列出最近五个正式版本，按纯文本显示发布说明。
- 编辑[快速上手](../user/quick-start.zh-CN.md)时同步核对适用版本。保留六个二级标题的顺序，对应 library、find、lcsc、verify、git、remote。操作步骤使用三级标题。截图使用 docs/assets/screenshots 内的相对 PNG 路径，提交前检查隐私信息。图标取 resources/icons/app.ico，字标复用 webui/public/kiforge-wordmark.png。
- 首页的 site/home.js 在本地识别平台。浏览器明确提供架构和位数后，Windows x64 优先 EXE，macOS 按 Apple Silicon 或 Intel 选择 DMG，Linux x64 由用户选择格式。只知道系统时把对应系统排在前面，移动端或系统未知时列出全部平台。脚本不可用时下载入口指向对应的 GitHub Release。
- 新增下载格式时先核对 scripts/verify_distributions.py 和实际发布附件，再更新 scripts/build_pages.py 的 FORMATS、tests/pages/test_site.py 的独立样本及浏览器断言。校验文件和每个列出的下载都必须精确匹配。
- 只有构建环境使用 MIT 许可的 markdown-it-py 和 mdurl。更新依赖需核查许可证、公告与 wheel 哈希，同步 site/requirements.txt。禁用原始 HTML，输出仅接受本地文件和 GitHub HTTPS 链接。

## 本地预览

从仓库根目录运行。使用 Python 3.13、Node 24、Chrome 和已登录的 GitHub CLI。可用 CHROME 指定浏览器路径。依赖只需在独立 Python 环境准备一次。

```sh
python -m pip install --only-binary=:all: --require-hashes -r site/requirements.txt
python -B -m unittest discover -s tests/pages -v
python -B scripts/pages_release.py
python -B scripts/build_pages.py
node scripts/test-pages.mjs
```

获取命令写入 build/releases.json。渲染和测试可离线完成。默认产物位于 build/pages，重复构建请传入新的空路径，如 `--output build/preview2`，浏览器测试可接收对应首页的 file URL。PR 使用固定样本，检查后可下载 pages-preview，不能部署。

## 发布与恢复

1. Pages 工作流在 main 相关路径变化、Release 工作流成功结束、人工发布变动或手动触发时核对当前正式版。自动发版核对 publish 作业名称、发布目标提交和版本，跳过演练。若修改发布作业名需同步 scripts/pages_release.py。人工变动先由无写权限的 Pages release signal 通知 main，避免对标签代码授予部署权限。
2. 首次启用时记录旧发布源和最后可用提交。允许 github-pages 环境从 main 部署，保留 gh-pages 回退权限。将 Pages 发布源改为 GitHub Actions，仓库变量 WINNOW_PAGES 设为 enabled。进入 Actions → Pages → Run workflow，选择 main。仅替换附件、修复错误或重试过期构建时也可手动触发。
3. 生产构建串行执行，部署前复核 main 提交与发布快照。核对任务摘要、线上 snapshot.txt 和下载目标。来源发生变化时旧产物不部署，新发布或文档事件会重新构建。如无后续事件，手动运行 Pages。缺包时先修复 Release。正式版全部撤回后，首页只提供发布列表链接。
4. 出现回归时停用 WINNOW_PAGES，检查在途部署。可在 main 通过回退 PR 恢复上一份源码并重新发布。若首次切换失败，在 Settings → Pages 恢复 Deploy from a branch，选择 gh-pages 和根目录，核对首页、guide.html 与下载目标。旧分支保留切换时的静态站，回退前须确认旧包仍然可用。
