#!/usr/bin/env bash
# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

# See ../../docs/zh-CN/testing.md. Requires Bash 4+, Python 3, CMake and Ninja.
set -euo pipefail
if [[ ${BASH_SOURCE[0]} != "$0" ]]; then
  echo '请执行此脚本；加载环境请用 source <(bash run_tests.sh env)。' >&2
  return 2
fi
script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
default_repo=$(cd -- "$script_dir/../../../../.." && pwd -P)
die() { echo "错误：$*" >&2; exit 2; }
usage() {
  cat <<'EOF'
用法：run_tests.sh [--config FILE] COMMAND [GROUP] [OPTIONS]
  doctor [GROUP]       检查工具及当前组所需的数据目录
  env                 输出可 source 的环境变量
  sources             查看数据源 GitHub/官网/Google Drive 与下载说明
  configure standalone|tools
  build GROUP         配置并构建对应目标
  list [GROUP]        仅列出已有构建中的分层测试（默认 local），不构建、不执行
  test [GROUP]        默认 local；检查依赖、配置、构建、运行，输出日志和 JUnit

分层 GROUP（CTest 正则，任一跳过视为未通过）：
  local：仓内单元测试和固定参考，无需外部 PDK、ISPD 或 OpenDB
  bundled：只跑仓内样本与固定参考
  live-bundled：仓内输入与实际 OpenDB 对照，无需外部设计
  live：全部常规 OpenDB 对照，包括外部设计和自选路由
  external：外部 GCD、iFP 配对及可选工具读回
  large：完整 PDK、ISPD、大设计和归档，test large 自动开启大测开关
  stress：仓内生成的百万级规模测试，不读取外部设计
  host：依赖当前权限、扩展属性和 ACL 的测试

原目标 GROUP（GTest 过滤器）：unit | io | binary | diff | irt | idrc | all
  diff：DEF corpus 语义固定点与 OpenDB normalization 差分
  irt：Wrap.* + SelfCheck.* + Writeback.*
  all：unit io binary diff irt idrc，失败后继续其他组并汇总

选项：
  --config FILE       Bash 配置文件（仅加载你信任的文件，建议放仓库外）
  --no-build          复用现有构建；配置/源码变化后请重新构建
  --filter PATTERN    在指定组内过滤，分层组也支持 list --filter
  --large             仅为原目标组传递大测开关，不扩大分层组的范围
  --strict            任何 SKIP 也返回非零
  --jobs N            构建并行度，默认 nproc；测试进程仍串行
  --output DIR        本次输出的父目录；每次创建唯一子目录
  -h, --help

示例：
  ./run_tests.sh doctor
  ./run_tests.sh test
  ./run_tests.sh test bundled
  ./run_tests.sh test live-bundled
  ./run_tests.sh list large
  ./run_tests.sh test large --filter '^Ispd18/.*/test1( |$)'
  ./run_tests.sh test stress
  ./run_tests.sh test io
  ./run_tests.sh test irt --filter 'Wrap.*:SelfCheck.*'
EOF
}
# Source config before defaults; command-line options are applied afterwards.
args=("$@")
for ((i=0; i<${#args[@]}; i++)); do
  if [[ ${args[i]} == --config ]]; then
    ((i+1<${#args[@]})) || die '--config 缺少文件'
    config=${args[i+1]}; [[ -f $config ]] || die "配置不存在：$config"
    # shellcheck disable=SC1090
    source "$config"
    i=$((i+1))
  fi
done
: "${ECCDB_SRC:=$default_repo}"
ECCDB_SRC=$(cd -- "$ECCDB_SRC" && pwd -P)
: "${ECCDB_WORKSPACE:=$(dirname -- "$ECCDB_SRC")}"
: "${ECCDB_TEST_DATA_ROOT:=$ECCDB_WORKSPACE}"
: "${ECCDB_ISPD18_ROOT:=$ECCDB_WORKSPACE/reference/ispd2018}"
: "${ECCDB_ISPD19_ROOT:=$ECCDB_WORKSPACE/reference/ispd2019}"
: "${OPENROAD_SOURCE_DIR:=$ECCDB_WORKSPACE/OpenROAD}"
: "${OPENDB_PYTHON:=python3}"
: "${OPENDB_PYTHON_MODULE_DIR:=${OPENDB_PYTHONPATH:-$OPENROAD_SOURCE_DIR/bazel-bin/src/odb}}"
: "${OPENDB_PYTHONPATH:=$OPENDB_PYTHON_MODULE_DIR}"
: "${ECCDB_DIFF_BUILD:=$ECCDB_SRC/build/eccdb-differential}"
: "${ECCDB_LOCAL_BUILD:=$ECCDB_SRC/build/eccdb-local}"
: "${ECCDB_TOOLS_BUILD:=$ECCDB_SRC/build/adapter-differential}"
: "${ECCDB_TOOLS_BIN:=$ECCDB_SRC/bin}"
: "${ECCDB_BUILD_JOBS:=$(nproc)}"
: "${ECCDB_NET_COMPARE_THREADS:=128}"
: "${ECCDB_RT_THREAD_NUMBER:=128}"
: "${OMP_NUM_THREADS:=$(nproc)}"
: "${ECCDB_KEEP_TEMP:=1}"
: "${ECCDB_RESULTS_ROOT:=/tmp/eccdb-test-results}"
: "${UV_INDEX_URL:=https://pypi.tuna.tsinghua.edu.cn/simple}"
: "${PIP_INDEX_URL:=$UV_INDEX_URL}"
# The C++ tests use getenv()!=nullptr: exporting 0 would ENABLE stress tests.
for flag in ECCDB_RUN_LARGE_DEF_TESTS ECCDB_RUN_LARGE_DESIGN_BINARY_TESTS; do
  case ${!flag:-} in ''|0|false|OFF) unset "$flag";; 1|true|ON) export "$flag=1";; *) die "$flag 必须为 0 或 1";; esac
done
command_name= group= filter= no_build=0 strict=0
while (($#)); do
  case $1 in
    -h|--help) usage; exit 0;;
    --config) (($#>=2)) || die '--config 缺少值'; shift 2;;
    --no-build) no_build=1; shift;;
    --strict) strict=1; shift;;
    --large) export ECCDB_RUN_LARGE_DEF_TESTS=1 ECCDB_RUN_LARGE_DESIGN_BINARY_TESTS=1; shift;;
    --filter|--jobs|--output)
      (($#>=2)) || die "$1 缺少值"
      case $1 in
        --filter) [[ -n $2 ]] || die '--filter 不能为空'; filter=$2;;
        --jobs) ECCDB_BUILD_JOBS=$2;; --output) ECCDB_RESULTS_ROOT=$2;;
      esac
      shift 2;;
    -*) die "未知选项：$1";;
    *) if [[ -z $command_name ]]; then command_name=$1; elif [[ -z $group ]]; then group=$1; else die "多余参数：$1"; fi; shift;;
  esac
done
[[ -n $command_name ]] || { usage; exit 0; }
if [[ ( $command_name == test || $command_name == list ) && -z $group ]]; then group=local; fi
tier_label= local_build=0
case $group in
  local) tier_label='^eccdb_(core|bundled)$';;
  bundled|live-bundled|live|external|large|stress|host) tier_label="^eccdb_${group//-/_}$";;
esac
if [[ -n $tier_label ]]; then
  strict=1
  unset GTEST_FILTER GTEST_OUTPUT ECCDB_RUN_LARGE_DEF_TESTS ECCDB_RUN_LARGE_DESIGN_BINARY_TESTS
  if [[ $group == large && $command_name == test ]]; then
    export ECCDB_RUN_LARGE_DEF_TESTS=1 ECCDB_RUN_LARGE_DESIGN_BINARY_TESTS=1
  fi
fi
case $group in local|bundled|stress|host|live|live-bundled) local_build=1;; esac
if ((local_build)); then
  ECCDB_TEST_DATA_ROOT=$ECCDB_SRC
  unset ECCDB_ICS55_V2_ROOT ECCDB_ICS55_V2_GCD_DEF ECCDB_IFP_MANIFEST ECCDB_IFP_PAIR_ROOT
  unset ECCDB_ISPD18_ROOT ECCDB_ISPD19_ROOT ECCDB_TOOL_LEF_LIST ECCDB_TOOL_DEF
  if [[ $group != live ]]; then
    unset OPENROAD_SOURCE_DIR ECCDB_ROUTED_DEF ECCDB_ROUTED_LEF ECCDB_ROUTED_EXTRA_LEFS ECCDB_ROUTED_EXPECTED_DEF
  fi
  if [[ $group != live && $group != live-bundled ]]; then
    unset OPENDB_PYTHON OPENDB_PYTHON_MODULE_DIR OPENDB_PYTHONPATH OPENDB_TCL
  fi
fi
for number in ECCDB_BUILD_JOBS ECCDB_NET_COMPARE_THREADS ECCDB_RT_THREAD_NUMBER OMP_NUM_THREADS; do
  [[ ${!number} =~ ^[1-9][0-9]*$ ]] || die "$number 必须是正整数"
done
optional_paths=(OPENDB_TCL ECCDB_ICS55_V2_ROOT ECCDB_ICS55_V2_GCD_DEF ECCDB_IFP_MANIFEST ECCDB_IFP_PAIR_ROOT
                ECCDB_ROUTED_LEF ECCDB_ROUTED_DEF ECCDB_ROUTED_EXPECTED_DEF ECCDB_TOOL_LEF_LIST ECCDB_TOOL_DEF)
for path_var in ECCDB_WORKSPACE ECCDB_TEST_DATA_ROOT ECCDB_ISPD18_ROOT ECCDB_ISPD19_ROOT "${optional_paths[@]}" \
  OPENROAD_SOURCE_DIR OPENDB_PYTHON_MODULE_DIR OPENDB_PYTHONPATH ECCDB_LOCAL_BUILD ECCDB_DIFF_BUILD ECCDB_TOOLS_BUILD ECCDB_TOOLS_BIN \
  ECCDB_RESULTS_ROOT; do
  [[ -n ${!path_var:-} ]] || continue
  printf -v "$path_var" '%s' "$(realpath -ms -- "${!path_var}")"
done
if [[ -n ${ECCDB_ROUTED_EXTRA_LEFS:-} ]]; then
  [[ :$ECCDB_ROUTED_EXTRA_LEFS: != *::* ]] || die 'ECCDB_ROUTED_EXTRA_LEFS 含空路径'
  IFS=: read -r -a extra_lefs <<< "$ECCDB_ROUTED_EXTRA_LEFS"
  ECCDB_ROUTED_EXTRA_LEFS=$(realpath -ms -- "${extra_lefs[@]}" | paste -sd: -)
fi
if [[ -n ${OPENDB_PYTHON:-} && $OPENDB_PYTHON != */* ]] && command -v "$OPENDB_PYTHON" >/dev/null; then
  OPENDB_PYTHON=$(command -v "$OPENDB_PYTHON")
fi
if [[ ${OPENDB_PYTHON:-} == */* ]]; then OPENDB_PYTHON=$(realpath -ms -- "$OPENDB_PYTHON"); fi
export ECCDB_SRC ECCDB_WORKSPACE ECCDB_TEST_DATA_ROOT ECCDB_ISPD18_ROOT ECCDB_ISPD19_ROOT
export OPENROAD_SOURCE_DIR OPENDB_PYTHON OPENDB_PYTHONPATH OPENDB_PYTHON_MODULE_DIR
export ECCDB_LOCAL_BUILD ECCDB_DIFF_BUILD ECCDB_TOOLS_BUILD ECCDB_TOOLS_BIN ECCDB_BUILD_JOBS
export ECCDB_NET_COMPARE_THREADS ECCDB_RT_THREAD_NUMBER OMP_NUM_THREADS ECCDB_KEEP_TEMP
export "${optional_paths[@]}" ECCDB_ROUTED_EXTRA_LEFS ECCDB_RESULTS_ROOT UV_INDEX_URL PIP_INDEX_URL
print_env() {
  local name
  for name in ECCDB_SRC ECCDB_WORKSPACE ECCDB_TEST_DATA_ROOT ECCDB_ISPD18_ROOT ECCDB_ISPD19_ROOT \
    OPENROAD_SOURCE_DIR OPENDB_PYTHON OPENDB_PYTHONPATH OPENDB_PYTHON_MODULE_DIR ECCDB_LOCAL_BUILD ECCDB_DIFF_BUILD \
    ECCDB_TOOLS_BUILD ECCDB_TOOLS_BIN ECCDB_BUILD_JOBS ECCDB_NET_COMPARE_THREADS ECCDB_RT_THREAD_NUMBER \
    OMP_NUM_THREADS ECCDB_KEEP_TEMP "${optional_paths[@]}" ECCDB_ROUTED_EXTRA_LEFS ECCDB_RESULTS_ROOT UV_INDEX_URL PIP_INDEX_URL; do
    if [[ -v $name ]]; then printf 'export %s=%q\n' "$name" "${!name}"; else printf 'unset %s\n' "$name"; fi
  done
  for name in ECCDB_RUN_LARGE_DEF_TESTS ECCDB_RUN_LARGE_DESIGN_BINARY_TESTS; do
    if [[ -v $name ]]; then printf 'export %s=1\n' "$name"; else printf 'unset %s\n' "$name"; fi
  done
}
check_data() {
  python3 - "$1" <<'PY'
import os,sys,shutil
from pathlib import Path
group=sys.argv[1];e=os.environ; errors=[]
def need(path):
    p=Path(path)
    if not p.is_file() or p.stat().st_size==0: errors.append(str(p))
for tool in ['cmake','ninja','python3']:
    if not shutil.which(tool): errors.append('command: '+tool)
repo=Path(e['ECCDB_SRC'])
need(repo/'src/third_party/entt/entt/entt.hpp')
if errors:
    print('\n'.join('[MISSING] '+s for s in errors),file=sys.stderr);sys.exit(1)
print('[OK] '+group+' 所需目录/核心文件检查通过；完整语料由测试继续核验。')
PY
  case $1 in
    local|bundled|live|live-bundled) python3 "$ECCDB_SRC/src/database/eccdb/tests/tools/test_fixture_catalog.py";;
  esac
  if [[ $1 == live || $1 == live-bundled ]]; then
    if [[ -f $OPENDB_PYTHON && -f $OPENDB_PYTHONPATH/odb.py && -f $OPENDB_PYTHONPATH/_odb.so ]]; then
      PYTHONDONTWRITEBYTECODE=1 PYTHONPATH="$OPENDB_PYTHONPATH" "$OPENDB_PYTHON" -c 'import odb' || die 'OpenDB Python 绑定导入失败'
    elif [[ ! -f ${OPENDB_TCL:-} || ! -x ${OPENDB_TCL:-} ]]; then
      die '实时对照需要 OPENDB_PYTHON 和 OPENDB_PYTHONPATH，或可执行的 OPENDB_TCL'
    fi
  fi
}
if [[ -n $tier_label ]]; then
  command -v ctest >/dev/null || die '分层测试需要 CTest 3.21+'
  tier_build=$ECCDB_DIFF_BUILD
  if ((local_build)); then tier_build=$ECCDB_LOCAL_BUILD; fi
  tier_command=(ctest --test-dir "$tier_build" -L "$tier_label")
  if [[ -n $filter ]]; then tier_command+=(-R "$filter"); fi
fi
check_tier_build() {
  local cache=$tier_build/CMakeCache.txt
  [[ -f $cache && -f $tier_build/CTestTestfile.cmake ]] || die "请先执行 build $group，缺少分层构建：$tier_build"
  grep -Fxq "ECCDB_ECC_TOOLS_ROOT:PATH=$ECCDB_SRC" "$cache" || die '分层构建不属于当前源码，请重新构建'
  grep -Fxq 'ECCDB_STANDALONE_LEF_DEF:BOOL=ON' "$cache" || die '分层构建需要 LEF/DEF，请重新构建'
  grep -Fxq 'ECCDB_BUILD_TESTS:BOOL=ON' "$cache" || die '未启用 ECCDB_BUILD_TESTS，请重新构建'
}
[[ -z $filter || $command_name == test || $command_name == list ]] || die '--filter 仅用于 test 或 list'
case $command_name in
  env) print_env; exit;;
  sources) sed -n '/^## 外部数据来源与准备$/,$p' "$script_dir/../../docs/zh-CN/testing.md"; exit;;
  doctor)
    group=${group:-all}
    case $group in unit|io|binary|diff|irt|idrc|all) :;; *) [[ -n $tier_label ]] || die "未知检查组：$group";; esac
    print_env; check_data "$group"; exit;;
  list)
    [[ -n $tier_label ]] || die 'list 仅支持分层组，见 --help'
    check_tier_build
    "${tier_command[@]}" --show-only=json-v1 | python3 -c '
import json, sys
tests = json.load(sys.stdin)["tests"]
if not tests:
    sys.exit("没有匹配的测试，请检查过滤器和分层构建")
for test in tests:
    print(test["name"].split("  #", 1)[0])
print("Total Tests:", len(tests))'
    exit;;
  configure) [[ $group == standalone || $group == tools ]] || die 'configure 需要 standalone 或 tools';;
  build|test) case $group in unit|io|binary|diff|irt|idrc|all) :;; *) [[ -n $tier_label ]] || die '请指定有效 GROUP，见 --help';; esac;;
  *) die "未知命令：$command_name";;
esac
mkdir -p -- "$ECCDB_RESULTS_ROOT"
result_dir=$(mktemp -d "$ECCDB_RESULTS_ROOT/${command_name}-${group}.XXXXXX")
# Tool logs and failed fixtures stay under this invocation's output directory.
mkdir -p "$result_dir/tmp"
export TMPDIR="$result_dir/tmp"
print_env > "$result_dir/environment.sh"
git -C "$ECCDB_SRC" rev-parse HEAD > "$result_dir/commit.txt"
git -C "$ECCDB_SRC" diff > "$result_dir/worktree.patch"
if [[ -n ${OPENROAD_SOURCE_DIR:-} ]]; then git -C "$OPENROAD_SOURCE_DIR" rev-parse HEAD > "$result_dir/openroad-commit.txt" 2>/dev/null || true; fi
printf '结果目录：%s\n' "$result_dir"
printf 'cd -- %q\n' "$result_dir" > "$result_dir/commands.sh"
step=0
run_logged() {
  local label=$1; shift
  step=$((step+1))
  printf '%q ' "$@" >> "$result_dir/commands.sh"; printf '\n' >> "$result_dir/commands.sh"
  echo "[$step] $label"
  (cd -- "$result_dir" && "$@") 2>&1 | tee "$result_dir/$step-$label.log"
}
configure_build() {
  local kind=$1 build source
  local openroad=${OPENROAD_SOURCE_DIR:-} module_dir=${OPENDB_PYTHON_MODULE_DIR:-}
  local opts=()
  if [[ $kind == standalone ]]; then
    build=$ECCDB_DIFF_BUILD;source=$ECCDB_SRC/src/database/eccdb
    opts+=(-DECCDB_STANDALONE_LEF_DEF=ON)
    if ((local_build)); then
      build=$ECCDB_LOCAL_BUILD
      openroad= module_dir=
      opts+=(-DOPENDB_TCL_EXECUTABLE:FILEPATH= -DWP06B2_OPENROAD:FILEPATH= -DWP06B2_SIZER:FILEPATH=)
    fi
  else
    build=$ECCDB_TOOLS_BUILD;source=$ECCDB_SRC
  fi
  if [[ ! -f $build/CMakeCache.txt ]]; then
    opts+=(-G Ninja)
    if [[ -n ${CC:-} ]]; then opts+=("-DCMAKE_C_COMPILER=$CC");
    elif command -v gcc-13 >/dev/null; then opts+=(-DCMAKE_C_COMPILER=gcc-13); fi
    if [[ -n ${CXX:-} ]]; then opts+=("-DCMAKE_CXX_COMPILER=$CXX");
    elif command -v g++-13 >/dev/null; then opts+=(-DCMAKE_CXX_COMPILER=g++-13); fi
  fi
  run_logged "configure-$kind" cmake -S "$source" -B "$build" \
    -DCMAKE_BUILD_TYPE=Release -DECCDB_BUILD_TESTS=ON \
    "-DECCDB_TEST_DATA_ROOT=$ECCDB_TEST_DATA_ROOT" "-DOPENROAD_SOURCE_DIR=$openroad" \
    "-DOPENDB_PYTHON_MODULE_DIR=$module_dir" "${opts[@]}"
}
unit_targets=(eccdb_public_geometry_test eccdb_unified_geometry_test eccdb_design_test)
# Geometry persistence exercises import/edit/export behavior. Archive fixed-point
# coverage belongs to the binary group so `all` runs each target only once.
io_targets=(eccdb_geometry_persistence_test eccdb_def_design_roundtrip_test)
binary_targets=(eccdb_binary_database_archive_test eccdb_design_binary_database_archive_test)
diff_targets=(eccdb_def_full_corpus_semantic_test eccdb_opendb_design_differential_test)
select_group() {
  kind=standalone;selection='*'
  if [[ -n $tier_label ]]; then build=$tier_build; targets=(all); return; fi
  case $1 in
    unit) targets=("${unit_targets[@]}");;
    io) targets=("${io_targets[@]}");;
    binary) targets=("${binary_targets[@]}");;
    diff) targets=("${diff_targets[@]}");;
    irt) kind=tools;targets=(irt_adapter_differential_test);selection='Wrap.*:SelfCheck.*:Writeback.*';;
    idrc) kind=tools;targets=(idrc_adapter_differential_test);selection='Wrap.*:Shapes.*:SelfCheck.*';;
  esac
  [[ -z $filter ]] || selection=$filter
  if [[ $kind == tools ]]; then build=$ECCDB_TOOLS_BUILD; else build=$ECCDB_DIFF_BUILD; fi
}
prepared_standalone=0 prepared_tools=0
prepare_group() {
  if ((no_build)); then
    [[ -f $build/CMakeCache.txt ]] || die "没有构建配置：$build"
    if [[ -n $tier_label ]]; then check_tier_build; fi
    if [[ $kind == standalone && $local_build == 0 ]]; then
      local actual
      actual=$(sed -n 's/^ECCDB_TEST_DATA_ROOT:PATH=//p' "$build/CMakeCache.txt")
      [[ $actual == "$ECCDB_TEST_DATA_ROOT" ]] || die "已编译数据根目录为 $actual；去掉 --no-build 重新配置"
    fi
    return
  fi
  if [[ $kind == standalone && $prepared_standalone == 0 ]]; then configure_build standalone; prepared_standalone=1; fi
  if [[ $kind == tools && $prepared_tools == 0 ]]; then configure_build tools; prepared_tools=1; fi
  run_logged "build-$active_group" cmake --build "$build" --parallel "$ECCDB_BUILD_JOBS" --target "${targets[@]}"
}
find_binary() {
  local target=$1 found
  if [[ $kind == tools ]]; then
    [[ -x $ECCDB_TOOLS_BIN/$target ]] || die "找不到 $ECCDB_TOOLS_BIN/$target；自定义输出目录请设置 ECCDB_TOOLS_BIN"
    printf '%s\n' "$ECCDB_TOOLS_BIN/$target"
  else
    found=$(find "$build/tests" -type f -name "$target" -executable -print -quit)
    [[ -n $found ]] || die "找不到已构建目标：$target"
    printf '%s\n' "$found"
  fi
}
if [[ $command_name == configure ]]; then configure_build "$group"; exit; fi
failures=0 executed=0
run_test_group() {
  local target binary listfile
  if [[ -n $tier_label ]]; then
    executed=$((executed+1))
    if ! run_logged "$active_group" "${tier_command[@]}" --no-tests=error --output-on-failure \
      --output-junit "$result_dir/$active_group.xml"; then failures=$((failures+1)); fi
    return
  fi
  for target in "${targets[@]}"; do
    binary=$(find_binary "$target")
    listfile=$result_dir/$active_group-$target.list
    "$binary" --gtest_list_tests "--gtest_filter=$selection" > "$listfile"
    # Parse GTest's own filtering, including parameterized suites; no shell eval.
    python3 - "$listfile" > "$listfile.names" <<'PY'
import sys
suite=''
for line in open(sys.argv[1]):
    clean=line.split('#',1)[0].strip()
    if not clean:continue
    if not line[0].isspace() and clean.endswith('.'):suite=clean
    elif line.startswith('  ') and suite:
        name=suite+clean
        if not any(part.startswith('DISABLED_') for part in name.replace('.','/').split('/')):print(name)
PY
    [[ -s $listfile.names ]] || { echo "[未匹配] $target: $selection"; continue; }
    executed=$((executed+1))
    if run_logged "$active_group-$target" "$binary" "--gtest_filter=$selection" "--gtest_output=xml:$result_dir/$active_group-$target.xml"; then :; else failures=$((failures+1)); fi
  done
}
groups=("$group")
if [[ $group == all ]]; then
  groups=(unit io binary diff irt idrc)
fi
for active_group in "${groups[@]}"; do
  select_group "$active_group"
  if [[ $command_name != build ]]; then check_data "$active_group"; fi
  prepare_group
  if [[ $command_name == test ]]; then run_test_group; fi
done
if [[ $command_name == test ]]; then
  ((executed>0)) || die '过滤器未匹配到任何测试，不能视为通过'
  if python3 - "$result_dir" "$strict" "$failures" <<'PY'
import json,sys,xml.etree.ElementTree as ET
from pathlib import Path
root=Path(sys.argv[1]);counts=dict(passed=0,failed=0,skipped=0)
for path in sorted(root.glob('*.xml')):
    tree=ET.parse(path)
    for test in tree.iter('testcase'):
        if test.find('failure') is not None or test.find('error') is not None:key='failed'
        elif test.find('skipped') is not None or test.get('status')=='notrun':key='skipped'
        else:key='passed'
        counts[key]+=1
counts['failed_commands']=int(sys.argv[3])
(root/'summary.json').write_text(json.dumps(counts,indent=2))
print('JUnit 汇总：',counts)
sys.exit(bool(counts['failed'] or (sys.argv[2]=='1' and counts['skipped']) or not sum(counts[k] for k in ['passed','failed','skipped'])))
PY
  then :; else failures=$((failures+1)); fi
fi
printf '结束：失败命令/汇总检查=%s，结果目录=%s\n' "$failures" "$result_dir"
((failures==0))
