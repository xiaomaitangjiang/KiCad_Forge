# CI 工作流与 PR 命名规范

决策日期：2026-12-08。
本文件约束 GitHub Actions 工作流标题（`name`、`run-name`）、作业与步骤标题（job/step `name`）、Pull Request 标题，以及通过 GitHub 合并产生提交时的标题与编码要求；常规 Git 提交消息继续遵守 [Git 提交规范](COMMIT_CONVENTIONS.md)（`CC-001`–`CC-011`）。
与 `COMMIT_CONVENTIONS.md` 一致，本规格约束后续新增或修改的工作流、PR 与合入操作，不要求改写既有提交历史。

## 设立背景

GitHub Actions 工作流若未显式声明顶层 `run-name`，运行列表与通知中的“CI 任务标题”会按触发事件自动回退：

- `pull_request` 事件回退为 **PR 标题**（或关联提交说明）；
- `push` 事件回退为 **head 提交标题行**；
- `workflow_dispatch` 事件仅回退为静态工作流 `name`，不体现分支或运行模式。

当提交或 PR 使用“说明如何核对 PR 与合并后的工作流结果”这类说明文小节标题时，Actions 面板就会直接把文档教程句式显示成一次 CI 构建任务的名称；若经非 UTF-8 命令行合入（如 `f415182` 的 `docs(CI): ?????? PR ?????????? (#13)`），还会连带让合并提交与后续 `push` 工作流标题一并变成问号乱码。因此必须把 **CI 任务标题** 与 **PR/提交变更摘要** 的职责彻底拆开并各自约束。

## 工作流与运行标题（`run-name`）

| 编号 | 拟定规则 |
| --- | --- |
| CI-001 | 所有 `.github/workflows/*.yml` 工作流必须在顶层显式声明 `run-name`，禁止省略 `run-name` 而依赖 GitHub Actions 默认回退到 PR 标题或提交消息作为 CI 任务标题。 |
| CI-002 | `run-name` 必须只表达 **工作流角色 + 触发方式 + 目标上下文**（例如 PR 编号与 `head -> base` 分支、推送分支名或发布模式），不得拼入 PR 标题、完整提交消息、文档章节句式或口语描述。 |
| CI-003 | `run-name` 表达式仅可使用启动前已就绪且结构可控的 `github`、`inputs` 或 `vars` 上下文，禁止引用不可用的 `needs`/`steps`/`jobs`/`env` 上下文，也不得拼接自由文本正文以防超长截断或乱码污染。 |
| CI-004 | 工作流顶层 `name` 用于固定标识流水线职责（如 `CI (Build & Test)`、`Release`），保持跨次运行稳定，不在静态 `name` 中写入 PR 编号、版本变更细节或单次触发事件。 |
| CI-005 | 日常构建与发布工作流的 `run-name` 必须可一眼区分核心上下文：`ci.yml` 至少区分 `pull_request`（含 PR 编号与源/目标分支）、`push`（含分支名）与 `workflow_dispatch`；`release.yml` 至少区分 `push`（`release`）与 `workflow_dispatch`（含 `dry-run` 预演或 `publish` 正式发布与分支名）。 |

### `run-name` 参考模板

以下为符合 `CI-001`–`CI-005` 的工作流写法示例（当前工作流尚未应用该改动，现状见下文「现状与差距」）：

```yaml
# .github/workflows/ci.yml
name: CI (Build & Test)
run-name: >-
  CI · ${{
    github.event_name == 'pull_request'
    && format('PR #{0} ({1} -> {2})', github.event.pull_request.number, github.head_ref, github.base_ref)
    || format('{0} {1}', github.event_name, github.ref_name)
  }}
```

```yaml
# .github/workflows/release.yml
name: Release
run-name: >-
  Release · ${{
    github.event_name == 'workflow_dispatch'
    && format('manual {0} ({1})', inputs.dry_run && 'dry-run' || 'publish', github.ref_name)
    || format('{0} {1}', github.event_name, github.ref_name)
  }}
```

按上述模板，PR #13（`ci/verify-split` 合入 `main`）、合并后推送 `main` 与手动 `dry_run` 发布演练将分别显示为：

- `CI · PR #13 (ci/verify-split -> main)`
- `CI · push main`
- `Release · manual dry-run (main)`

## 作业（Job）与步骤（Step）命名

| 编号 | 拟定规则 |
| --- | --- |
| CI-010 | 每个 job 必须显式声明 `name`（禁止省略而退回内部 key，如 `validate`），清晰说明该作业负责的验证层、平台/模式矩阵或发布阶段（例如 `Validate release ref and version`、`Plugin SDK, types and frontend regressions`、`${{ matrix.platform.name }} / ${{ matrix.mode }}`）。 |
| CI-011 | 每个包含命令执行的 `run` step 必须使用“动作 + 对象”的动宾短语概括实际检查、构建或打包行为（例如 `Lint the frontend`、`Verify static compression dependencies`、`Test real WebView2 editing, workbench recovery and plugin actions`）。禁止使用“说明如何…”、文档标题句式、“更新/测试一下”或单纯编号（`Step 1`）作为标题。 |
| CI-012 | 同一工作流内的 job `name` 与 step `name` 保持统一语言与命名粒度；当前 `.github/workflows/ci.yml` 与 `.github/workflows/release.yml` 统一使用简洁英文动宾短语与 `<platform> / <mode>` 矩阵命名，不混杂中英半句或长句解释。 |
| CI-013 | 受分支保护规则绑定的必填状态检查 job `name` 变更属于破坏性配置变更。当前 `main` 与 `release` 分支要求 `ci.yml` 的 5 项检查通过：`Plugin SDK, types and frontend regressions`、`linux-x64 / debug`、`windows-x64 / debug`、`macos-arm64 / debug`、`macos-x64 / debug`。新增或调整 `run-name` 时**不得擅自修改这 5 个 job `name`**；如确需更名，必须同步修改仓库分支保护配置并在变更说明中显式标注。 |
| CI-014 | job 与 step 标题只陈述实际执行范围，不把按平台或条件跳过的步骤夸大为全量验证；仅在特定平台运行的步骤必须明确标注适用环境或依赖对应 `if:` 条件。 |

## PR 标题、合并提交与编码要求

| 编号 | 拟定规则 |
| --- | --- |
| CI-020 | PR 标题必须遵循 [Git 提交规范](COMMIT_CONVENTIONS.md) 的 `type(scope): description` 结构（`CC-001`–`CC-003`），概括“改动了什么能力或文档、修复了什么问题”。**禁止**使用“说明如何…”、“如何…”、“关于…”等教程/章节标题句式，也不得使用“优化”“更新文档”“验证 CI”等含糊摘要。 |
| CI-021 | 通过 GitHub 执行 Merge Commit 或 Squash Merge 合入 `main` / `release` 时，最终生成的合并提交标题与正文同样必须遵守 `CC-001`–`CC-011` 与 `CI-020`；保留 `(#PR号)` 后缀时不得因截断而丢失关键对象或改动说明。 |
| CI-022 | 所有创建 PR、编辑 PR 标题/正文或执行远端合并的脚本、CLI 与 API 调用，必须显式以 UTF-8 编码传入与读取文本（例如在 Windows PowerShell 中使用 `--body-file`、UTF-8 JSON 请求体或设置控制台 UTF-8 编码，禁止依赖系统本地代码页直接传递中文命令行参数），并在合入前或网页端确认结果不含 `?` 替代乱码（如 `??????`）。 |
| CI-023 | 职责分离：PR 标题说明“代码或文档差异本身”，CI `run-name` 说明“哪条流水线在验证哪个 PR/分支/发布动作”。不得用 PR 标题充当 CI 任务名称，也不得为了迎合 CI 展示而省略 PR 的改动说明。 |
| CI-024 | 即使是为验证 CI 拆分、分支保护或打包链路而发起的专门验证 PR，也必须附带真实、受版本控制的有效改动并按实际内容命名（例如 `docs(CI): 补充 PR 与合并后工作流结果的核对说明`），禁止以无意义的“test CI”或文章式标题发起 PR。 |

## 不合规与合规写法对照

| 场景 | 不合规示例 | 规范写法 | 依据规则 |
| --- | --- | --- | --- |
| PR 的 CI 运行标题 | 省略 `run-name`，显示 PR 标题 `说明如何核对 PR 与合并后的工作流结果` | `CI · PR #13 (ci/verify-split -> main)` | CI-001、CI-002、CI-005 |
| 合并后 push CI 标题 | `docs(CI): ?????? PR ?????????? (#13)` | `CI · push main`（且合并提交自身保持 UTF-8 中文摘要） | CI-001、CI-021、CI-022 |
| Release 手动预演标题 | 仅显示静态工作流名 `Release` | `Release · manual dry-run (main)` | CI-001、CI-005 |
| Release 校验 job | 省略 `name`，退回显示 `validate` | `name: Validate release ref and version` | CI-010 |
| 文档更新 PR / 提交标题 | `docs(CI): 说明如何核对 PR 与合并后的工作流结果` | `docs(CI): 补充 PR 与合并后工作流结果的核对说明` | CI-020、CI-023 |
| GitHub 合并提交 | `docs(CI): ?????? PR ?????????? (#13)` | `docs(CI): 补充 PR 与合并后工作流结果的核对说明 (#13)` | CI-021、CI-022 |

## 现状与差距

以下记录从当前工作流文件与分支历史直接核对的结果：

| 检查对象 | 现状（已核对） | 差距 |
| --- | --- | --- |
| [ci.yml](../../.github/workflows/ci.yml) | 已声明 `name: CI (Build & Test)`、5 个带显式 `name` 的检查 job（`Plugin SDK, types and frontend regressions` 及 4 平台 `${{ matrix.platform.name }} / ${{ matrix.mode }}`）和英文动宾 step 标题；**未声明顶层 `run-name`**。 | 不满足 `CI-001`、`CI-002`、`CI-005`。需补充 `run-name` 并保持 5 个必填状态检查 job `name`（`CI-013`）不变。 |
| [release.yml](../../.github/workflows/release.yml) | 已声明 `name: Release`，`frontend`、`dmg-layout`、`build`、`publish` 均有显式 `name`；**未声明顶层 `run-name`**，且 **`validate` job 未设置显式 `name`**。 | 不满足 `CI-001`、`CI-005`、`CI-010`。需补充 `run-name` 并为 `validate` 增加 `name`。 |
| 历史 PR #13（`6512bd2` / `f415182`） | `6512bd2` 使用了“说明如何…”文章式标题；合入 `main` 的 `f415182` 出现了 `docs(CI): ?????? PR ?????????? (#13)` 问号乱码。 | 不满足 `CI-020`–`CI-022`。既有历史保留不改写，后续新建 PR、合并提交与工作流检查须执行本规范。 |

## 验收要求

后续落实工作流修改及对应回归测试时，应核对以下条件：

1. **YAML 与结构检查**：`ci.yml` 与 `release.yml` 均显式定义 `run-name`，其表达式不引用 `github.event.pull_request.title`、`github.event.head_commit.message`、`needs` 或 `steps`；两个工作流内所有 job 均显式声明 `name`。
2. **分支保护兼容性**：`ci.yml` 输出的 5 个状态检查名仍精确为 `Plugin SDK, types and frontend regressions`、`linux-x64 / debug`、`windows-x64 / debug`、`macos-arm64 / debug`、`macos-x64 / debug`（遵守 `CI-013`）。
3. **真实触发观察**：在 `pull_request`（含 `-> main` 与 `-> release`）、`push` 与 `workflow_dispatch`（含 `dry_run: true`）触发后，Actions 列表显示结构化 `run-name`，PR 标题与合入提交均遵循 `CC-001`–`CC-011`、`CI-020`–`CI-022` 且无问号乱码。
