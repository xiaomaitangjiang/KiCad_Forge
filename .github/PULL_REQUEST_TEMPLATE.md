## 变更摘要

- [ ] **单主题短分支（`BW-001`–`BW-003`）**：本 PR 仅聚焦单一主题，分支前缀符合 `feat/`、`fix/`、`refactor/`、`test/`、`ci/`、`docs/`、`chore/`、`hotfix/`（若依赖未合入前置分支，请在下方注明）。
- [ ] **规格与兼容性（`BW-004`、`CI-013`）**：未擅自改动 `docs/specs/`（如有修改已经用户明确确认），未改动 5 个受保护状态检查名称及插件共享运行时契约。
- [ ] **关联规则编号**：填写涉及的 `BW-*` / `CC-*` / `CI-*` / `FW-*` / `WP-*` / `ED-*` / `IC-*` / `IP-*` / `LW-*` 规则编号。
- [ ] **实测验证（`CC-010`）**：下列验证命令均针对本 PR 最新提交快照实际运行通过。

### 改动要点

1. 

### 实测命令与结果

- `python -B scripts/check_repository_layout.py`
- `python -B scripts/check_spec_governance.py`
