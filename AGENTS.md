# KiCad_Forge Agent 协作协议（Pre-flight 硬门禁）

动手修改任何代码或配置前，必须按顺序完成以下核对：

1. **开工前 Git Pre-flight（`BW-001`–`BW-003`）**：
   - 先执行 `git branch --show-current` 与 `git status`。
   - 若处于 `main` / `release`，或当前分支名与新任务主题无关，**必须先停下来提示并从最新 `main` 切新分支（或独立 worktree）**，前缀限定 `feat/`、`fix/`、`refactor/`、`test/`、`ci/`、`docs/`、`chore/`、`hotfix/`，严禁继续往旧特性分支堆叠无关改动。已在派单锁定的专用工作树内执行时，可直接使用当前分支。
   - 若下游任务依赖未合入的前置分支，须显式拉出新分支并在 PR 描述声明前置依赖。

2. **规格读取与变更门栓（`BW-004`）**：
   - 先读 `./docs/specs/README.md`，再按触及域读取并遵守对应规格（`IC-*`、`IP-*`、`LW-*`、`ED-*`、`WP-*`、`FW-*`；涉及 HTTP 接口查 `./docs/api/http-api.md` 对应章节；仅在提交、提 PR 或改工作流前读 `CC-*`、`CI-*`）。任务已指明适用规格时，可只读所列规格（不负责提交时免读 `CC-*`），仅在跨出既定范围时补读 `./docs/specs/README.md`。
   - `./docs/specs/` 代表短期内不会改变的决策，修改前必须先获用户明确授权，提交时显式设置 `ALLOW_SPEC_EDIT=1`。
   - 保持 `.github/workflows/ci.yml` 的 5 个受保护状态检查 job `name`（`CI-013`）与插件共享运行时契约不变。

3. **测试准入红线（`BW-005`）**：
   - 测试必须断言可观察行为、不变量、并发竞态、失败恢复或跨端契约。
   - **严禁**在 `webui/tests/unit/` 新建 Vite `createServer` 静态 HTML/CSS 正则单测、源码 `source.replace(...)` 字符串补丁 mock，或 `dist/`/打包脚本 grep 单测；严禁提交永久 `skip()` 死用例。
   - 新用例优先放进现有域套件，不建碎片微文件；验证结论只记录针对当前提交快照实测通过的命令（`CC-010`）。

4. **本地文档归属与本地钩子**：
   - 所有 AI 自动生成的计划、审计、草稿与报告统一放 `./docs/AgentDocs/`（已 `.gitignore`，不纳入 Git 提交）。目录存在时可参考 `docs/AgentDocs/README.md`，但需以源码与实测为准。
   - 启用仓库本地门禁：`git config core.hooksPath .githooks`。
