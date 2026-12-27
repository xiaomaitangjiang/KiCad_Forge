# C++ API reference / C++ API 参考文档

本项目使用 [MrDocs](https://github.com/cppalliance/mrdocs) 为两个独立范围生成 C++ API 参考：

| 目标 | 范围 | 配置 |
| --- | --- | --- |
| `launcher` | `libs/launcher/include/launcher/` 的独立头文件库 | `libs/launcher/mrdocs.yml` |
| `kforge` | `src/` 下 `kforge::*` 的核心模块（`core`、`classifier`、`correspondence`、`plugin`、`util`） | `docs/mrdocs/kforge.yml` |

文档生成不参与应用构建，也不修改 `xmake.lua`、根 `compile_commands.json` 或打包流程。MrDocs 可执行文件、生成器输入与产物都在被忽略的目录中，随时可以整体移除。

## 安装 MrDocs

使用官方 `MrDocs-2026.11.10-win64.zip`（SHA256 `e1d4e2c492dfbc871cefbb2d6cf29768738c90ff6a95618662f6ed091119266b`）。该版本内部为 MrDocs `0.8.0`、LLVM `23.0.0git`。

解压到仓库的 `.cache/mrdocs/`，把归档内的 `bin/`、`share/` 放到该目录下，使可执行文件位于 `.cache/mrdocs/bin/mrdocs.exe`。Linux/macOS 使用同版本对应平台的官方归档，目录结构相同。`.cache/` 与 `build/` 已被 `.gitignore` 忽略，不要把二进制或生成结果提交到仓库。

脚本按以下顺序查找 MrDocs：

1. `--mrdocs <path>`；
2. `MRDOCS_BIN` 环境变量；
3. `.cache/mrdocs/bin/mrdocs.exe`（Linux/macOS 为 `.cache/mrdocs/bin/mrdocs`）；
4. `PATH` 中的 `mrdocs`；
5. `.cache/mrdocs/` 下的递归查找。

## 前置条件

- 已运行过 xmake 配置或构建，根目录存在 `compile_commands.json`。脚本只读取它来复用真实编译参数，不会覆盖该文件。
- Python 3.10+，脚本只用标准库。
- Windows 下需能解析 `windows.h`、`pcre2.h`、`sqlite3.h` 等依赖；当前配置沿用 xmake 生成的编译参数。
- 建议使用默认 `build_tests=y` 配置，以便 launcher 复用测试目标的编译参数。`--build_tests=n` 时脚本也能回退到 `src/main.cpp` 的参数。

## 使用驱动脚本

```powershell
# 生成两个目标的 HTML，输出到 build/docs/<target>/html/
python -B scripts/generate_cpp_docs.py --target all

# 只提取与校验，不生成页面（等价于 --generator no-op）
python -B scripts/generate_cpp_docs.py --target all --check

# 单个目标与其它生成器
python -B scripts/generate_cpp_docs.py --target launcher --generator adoc
python -B scripts/generate_cpp_docs.py --target kforge --generator json
```

支持的命令行参数：

| 参数 | 说明 |
| --- | --- |
| `--target launcher\|kforge\|all` | 选择生成范围，默认 `all`。 |
| `--generator html\|adoc\|xml\|json\|no-op` | 选择 MrDocs 生成器，默认 `html`。 |
| `--check` | 只提取和校验；优先于 `--generator`。 |
| `--mrdocs PATH` | 指定 MrDocs 可执行文件。 |
| `--strict-warnings` | 把 MrDocs 警告当作错误（`--warnings --warn-as-error`）。 |

脚本每次生成前会清空对应输出目录，避免上一次运行的旧页面残留。所有中间文件都在 `build/docs/` 下：

| 路径 | 内容 |
| --- | --- |
| `build/docs/launcher/compile_commands.json` | launcher 专用编译数据库（聚合头文件 TU）。 |
| `build/docs/launcher/all_headers.cpp` | 由脚本生成的聚合翻译单元，只包含 `<launcher/launcher.hpp>`。 |
| `build/docs/launcher/<generator>/` | launcher 文档产物。 |
| `build/docs/kforge/compile_commands.json` | 过滤后的 `src/` 编译数据库。 |
| `build/docs/kforge/<generator>/` | kforge 文档产物。 |

脚本会删除编译命令中的 `-o` / `/Fo` 等输出参数，把 `-I`、`-isystem`、`-include` 等路径改为绝对路径，并过滤 kforge 数据库中的测试翻译单元和 `src/third_party/`。

## 注释约定

项目内的 API 注释统一使用 `///`，MrDocs 支持 Javadoc/Doxygen 与 Markdown 子集语法。模块头部的普通 `//` 说明保留原有用途，不作为 API 文档。

- 公开声明使用 `///`。需要多段时用 `@brief` 起头，按需添加 `@tparam`、`@param`、`@return`、`@note`。
- 列表请使用 `- `（或 Javadoc `@li`）且置于 `@brief` 与空 `///` 行之后，列表与后续段落之间保留一个空 `///` 行；`* ` 与裸 `1. ` 在 MrDocs 0.8.0 下会被压成普通文本段落，需要编号时请写 `- 1. ...`。
- 结构体字段、枚举项用行尾 `///<` 或上置 `///`。
- `.cpp` 内部辅助函数继续使用普通 `//`，不写 `///`。
- `launcher` 头文件保持与 `libs/launcher/README.md` 一致的英文注释；`kforge` 核心头文件按各文件现有语言风格补充说明，标签和代码标识保持英文。
- 中文正文可直接渲染。MrDocs 会自动截取摘要，多句中文建议用 `@brief` 明确首句，避免整段被当作摘要。

## 配置说明

两份配置都用 `include-symbols` 限定公开命名空间，并把实现细节标记为 `implementation-defined`：

- launcher 使用 `launcher::detail::**` 隐藏 `detail` 命名空间，并排除 `std::**`。
- kforge 分别列出 `kforge::classifier::detail` 与 `kforge::util::detail`。MrDocs 0.8.0 对末尾 `::**` 形式隐藏嵌套命名空间并不可靠，因此使用字面量模式。
- kforge 另外排除 `*::testing::**`、`httplib::**`、`std::**` 和 `src/third_party/`，并用 `file-patterns` 限定只提取 `*.h` / `*.hpp`，防止 `ScopedStmt`、`using json = ...` 等仅实现文件可见的符号泄露到 API 参考中。

launcher 的编译数据库来自 `launcher_tests.cpp` 的编译参数，但解析的是聚合头文件 TU。原因是测试文件包含 ABI 相关的 `static_assert`，在 MrDocs 自带的 Clang/ABI 下不成立；这不是文档覆盖范围的缩减。

当前 kforge 配置不包含 `src/interface`、`src/platform`、`src/cli`，平台条件编译差异留到后续阶段处理。

## 验收

```powershell
python -B scripts/generate_cpp_docs.py --target launcher
python -B scripts/generate_cpp_docs.py --target kforge
python -B scripts/generate_cpp_docs.py --target all --check
xmake build -y
xmake test -v
python -B scripts/check_repository_layout.py
```

`--target launcher --check` 应零错误、零警告。kforge 目前仍会输出未文档化符号的警告，但 MrDocs 退出码为 0；需要严格门禁时再加 `--strict-warnings`，并先补齐对应符号的 `///` 注释。

## 已知限制

- MrDocs 不提供 `@file` 命令。头文件级总说明写在普通 `//` 注释中，命名空间说明写在命名空间声明前的 `///`。
- 编译参数来自本机 xmake 配置。不同平台/编译器生成的符号集合可能不同，当前不把 HTML 产物作为跨平台 API 契约。
- 本流程尚未接入 CI；如需在线预览，应另建独立的低频 workflow，不改变现有四平台 Debug/Release 门禁时间。
