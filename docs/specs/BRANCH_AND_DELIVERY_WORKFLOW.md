# 分支管理、规格门禁与测试准入规范

决策日期：2026-12-11。
本文件约束仓库分支拓扑、单主题短分支纪律、稳定规格变更审批与闭环，以及测试价值准入红线；提交消息格式遵守 [Git 提交规范](COMMIT_CONVENTIONS.md)（`CC-001`–`CC-011`），工作流与 PR 命名遵守 [CI 工作流与 PR 命名规范](CI_WORKFLOW_CONVENTIONS.md)（`CI-001`–`CI-024`）。

## 规则总表

| 编号 | 规则定义 | 强制落点 |
| --- | --- | --- |
| **BW-001** | 双常驻分支：`main` 为日常开发主干，`release` 仅接收来自 `main` 或 `hotfix/*` 且已递增 `VERSION` 的 PR；禁止在 `main`/`release` 上直接提交常规业务代码。 | `.githooks/pre-commit`、GitHub 分支保护、`.github/workflows/ci.yml` |
| **BW-002** | 一主题一分支：任何特性、修复、重构、单测清理、CI 或文档改动均从最新 `main` 拉出独立短期分支，前缀限定为 `feat/`、`fix/`、`refactor/`、`test/`、`ci/`、`docs/`、`chore/`、`hotfix/`，合入后删除源分支。 | `AGENTS.md`、`scripts/check_spec_governance.py` |
| **BW-003** | 禁止旧分支堆叠无关需求：不得在已有特性分支追加无关新功能或新计划；若下游任务依赖未合入前置分支，须显式新拉分支并在 PR 描述声明前置依赖。 | `AGENTS.md`、`.github/PULL_REQUEST_TEMPLATE.md` |
| **BW-004** | Spec 变更审批与闭环：修改 `docs/specs/` 必须先经用户明确确认；新增或修订的规范必须同批落地自动化门禁或登记明确跟进分支，不得留下无校验的空头规则。 | `.githooks/pre-commit`（`ALLOW_SPEC_EDIT=1` 门栓）、`AGENTS.md` |
| **BW-005** | 测试价值准入准则（Test Charter）：测试必须断言可观察行为、核心不变量、并发竞态、失败恢复或跨端契约；**禁止**在 `webui/tests/unit/` 启动 Vite `createServer` 做静态 HTML/CSS class/文案正则匹配、对源码做字符串替换补丁，或 `fs.readFileSync` grep 源码/打包脚本/`dist` 产物；禁止提交永久 `skip()` 死用例或将测试运行器自测混入业务单测。 | `.githooks/pre-commit`、`scripts/check_spec_governance.py` |

## 本地启用与应急开关

1. 克隆仓库后一次性启用版本化 Git Hooks：
   ```bash
   git config core.hooksPath .githooks
   ```
2. 经用户明确授权修改 `docs/specs/` 提交时，需显式设置环境变量：
   ```bash
   ALLOW_SPEC_EDIT=1 git commit ...
   ```
3. 常规业务开发禁止绕过常驻分支保护；仅在特殊维护场景且已确认风险时允许使用 `ALLOW_PROTECTED_COMMIT=1`。

## 自动化验证

- 本地 `pre-commit` 与 `commit-msg` 统一调用 `python -B scripts/git_hook_check.py`。
- CI 门禁在 `Plugin SDK, types and frontend regressions` 作业中执行 `python3 -B scripts/check_spec_governance.py`，核验工作流 `run-name`、受保护检查名（`CI-013`）、PR 标题与分支前缀（`CI-020`、`BW-002`）以及前端单测反模式（`BW-005`）。
