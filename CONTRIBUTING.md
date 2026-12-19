# 参与开发

[简体中文](CONTRIBUTING.md) | [English](CONTRIBUTING.en.md)

## 开发环境

| 工具 | 用途 | 是否必需 |
|------|------|----------|
| Python 3.10+ | `qbt_symbolize.py`、`qnx_ftrace.py`、单元测试 | 是 |
| QNX SDP 8.0 | 交叉编译 qbt、`libqmd.so`、adb 和测试程序（`source <QNX SDP 根目录>/qnxsdp-env.sh`） | 编译和上板测试时 |
| `sshpass` | 部署到 target | 部署和上板测试时 |
| `make` | 构建入口 | 编译时 |
| ruff、black、clang-format、shellcheck | 代码风格检查和格式化 | 提交前 |

代码风格工具的版本要和 CI 一致，否则本地通过而 CI 失败：

```bash
python3 -m pip install ruff==0.17.6 black==26.12.0 clang-format==23.1.5
```

target 的登录信息通过环境变量传入，不要写进代码、脚本、文档或提交信息：

```bash
export TARGET_HOST=root@<target-ip>
export TARGET_PASS=<密码>
```

## 开发流程

1. 新建分支进行修改，不要直接在 `main` 上提交。
2. 修改代码后先在本地运行检查和测试（见下）。
3. 提交并推送到 GitHub，发起 Pull Request，CI 通过后合并。

## 提交前检查

```bash
make format       # Automatically format Python / C / C++ code
make lint         # ruff, black, clang-format, shellcheck
make test-unit    # Unit tests; no target required
```

有 QNX SDK 和 target 时，再运行上板测试：

```bash
make deploy
make test
```

## 提交约定

提交信息的格式是 `<type>: <description>`，type 取以下之一：

| type | 用途 |
|------|------|
| `feat` | 新功能 |
| `fix` | 修复缺陷 |
| `refactor` | 不改变行为的重构 |
| `perf` | 性能优化 |
| `docs` | 文档 |
| `test` | 测试 |
| `build` / `ci` | 构建系统、CI 配置 |
| `chore` | 其他杂项 |

示例：`feat(qmd): 支持通过 QMD_DUMP_FILE 指定报告路径`。

## 代码风格

| 语言 | 规范 | 工具 |
|------|------|------|
| Python | PEP 8，带类型注解，每行不超过 88 个字符 | ruff、black |
| C / C++ | 4 空格缩进，每行不超过 100 个字符，函数左花括号另起一行 | clang-format（配置在 `.clang-format`） |
| Shell | `#!/usr/bin/env bash` 开头，`set -u`，带用法注释 | shellcheck |
| Makefile | 命令用 tab 缩进，公共变量放在 `mk/qnx.mk` | — |
| Markdown | 每行不宜过长，代码块标明语言 | — |

其他约定：

- 代码注释和文档字符串统一使用英文；运行时提示和测试样例按现有接口保持。
- 对外文档保留中文说明，并提供同目录的 `.en.md` 英文版；修改用法时同步更新两种语言。
- 英文文档中的占位符、导航、图示和示例提示也使用英文；翻译真实输出时明确标注，
  不将译文冒充工具的原始输出。

- 测试代码放在 `tests/` 下对应的工具目录里，工具目录只放工具本身的源码。
- 编译产物不提交（已在 `.gitignore` 里）。C / C++ 的构建产物统一放在项目根目录的 `build/`
  （位置由 `mk/qnx.mk` 的 `BUILD_DIR` 定义），不要输出到源码目录。
- 修改了使用方法或行为时，同步更新 `docs/` 里对应的文档；版本号变化时更新
  `CHANGELOG.md`。

## 目录说明

- `qnx_backtrace/`、`qmd/`、`qnx_ftrace/`、`qnx_adb/`：各工具的源码。
- `tests/`：测试程序、集成测试脚本和单元测试，见 [`docs/testing.md`](docs/testing.md)。
- `docs/`：各工具的架构、使用说明和测试说明，见 [`docs/README.md`](docs/README.md)。
- `mk/qnx.mk`：各 Makefile 的公共部分（工具链、部署命令）。
- `.github/workflows/ci.yml`：CI，只运行 host 上的代码风格检查和单元测试。

## CI 的范围

CI 不安装 QNX SDK，也不连接 target，所以以下内容需要在本地验证：

- 交叉编译（`make`、`make deploy`）
- 上板测试（`make test` 中的 `test-qbt`、`test-signal`）
