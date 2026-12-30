# ecc-tools CI 说明

CI 位于 [.github/workflows/ci.yml](../../.github/workflows/ci.yml),包含四个 job:

```
build-wheel ──► test-python-api
(构建 manylinux wheel)   (安装 wheel,跑 Python API 集成测试)

eccdb-tests (独立 EccDB CTest)
nix-build   (Nix 构建)
```

## 触发条件与合并门禁

| 事件 | 触发范围 |
| --- | --- |
| `pull_request` | **所有 PR,无任何过滤**(见下文说明) |
| `push` | 仅 `main` 分支 |
| `workflow_dispatch` | 手动触发 |

`pull_request` 刻意**不配置 `paths` 过滤**:Build Wheel 和 Test Python API 是 main 分支
branch protection 的 required status checks,如果加了 `paths` 过滤,不匹配
路径的 PR(如只改 docs)永远不会产生这两个 check,required check 会一直处于
"Expected" 状态,导致 PR 无法合并。仓库为 public 仓库,Actions 分钟数不受限,
因此选择让每个 PR 无条件全量执行。

**配置合并门禁(一次性,网页操作)**:

Settings → Branches → Add branch protection rule `main` → 勾选
*Require status checks to pass before merging* → 选中以下 check(名称必须与
job 的 `name` 字段完全一致):

- `Build Wheel`
- `Test Python API`

## build-wheel

定义在 ci.yml 中,复用组合 action
[.github/actions/build-wheel/action.yml](../../.github/actions/build-wheel/action.yml)。

- 运行环境:`quay.io/pypa/manylinux_2_34_x86_64` 容器,ubuntu-latest runner。
- 步骤:
  1. `dnf` 安装构建依赖(boost/cairo/eigen/tbb/metis/tcl 等 + cmake/ninja/mold)。
  2. 使用 manylinux 自带 CPython 3.11(`/opt/python/cp311-cp311`)。
  3. sccache(编译缓存)+ uv 缓存 + `build/` 目录缓存(按 CMakeLists 哈希)。
  4. `uv build --wheel` + `auditwheel repair`,产出修复后的 wheel 到
     `dist/wheel/repaired/`。
- 产出:artifact `ecc-tools-wheel`,供下游 job 下载。

## test-python-api

`needs: build-wheel`，使用 manylinux_2_34 容器与 CPython 3.11。

该 job 安装修复后的 wheel，运行 `test/eccdb_python/` 的 SDK 测试，并用仓库内的 LEF/DEF 等 fixture 运行 EccDB、iLVS、iMJ 和 Verilog 导入冒烟。失败时上传 `test-artifacts/`。

## eccdb-tests

该 job 在 Ubuntu 24.04 上构建独立 Release EccDB，并运行 CTest。完整构建的原生操作回归在 `build-wheel` job 中执行。

## 本地复现 Python API 测试

使用已安装 ecc-tools wheel 和 pytest 的虚拟环境。`test/` 工作目录可避免源码包遮蔽 wheel 内的绑定。

```bash
cd test
python_bin=/path/to/venv/bin/python
export PYTHONPATH="$("$python_bin" -c 'import sysconfig; print(sysconfig.get_path("platlib"))')/ecc_tools_bin"
"$python_bin" -m pytest eccdb_python -v --maxfail=1
```
