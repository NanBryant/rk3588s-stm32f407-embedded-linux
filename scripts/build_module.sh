#!/usr/bin/env bash

set -Eeuo pipefail

# ==================================================
# RK3588S Embedded Linux Driver Build Script
# ==================================================

PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

KDIR="${KDIR:-$HOME/linux/orangepi-build/kernel/orange-pi-5.10-rk35xx}"

TOOLCHAIN_DIR="${TOOLCHAIN_DIR:-$HOME/linux/orangepi-build/toolchains/gcc-arm-11.2-2022.02-x86_64-aarch64-none-linux-gnu/bin}"

ARCH="${ARCH:-arm64}"

CROSS_COMPILE="${CROSS_COMPILE:-$TOOLCHAIN_DIR/aarch64-none-linux-gnu-}"

LOCALVERSION="${LOCALVERSION:--rockchip-rk3588}"

EXPECTED_RELEASE="${EXPECTED_RELEASE:-5.10.160-rockchip-rk3588}"

JOBS="${JOBS:-2}"

MODE="build"

# --------------------------------------------------
# 输出函数
# --------------------------------------------------

log() {
    echo "[INFO] $*"
}

warn() {
    echo "[WARN] $*" >&2
}

die() {
    echo "[ERROR] $*" >&2
    exit 1
}

usage() {
    echo "Usage:"
    echo "  $0 [--check] <module_directory>"
    echo
    echo "Examples:"
    echo "  $0 --check drivers/hello_world"
    echo "  $0 drivers/hello_world"
}

# --------------------------------------------------
# 参数处理
# --------------------------------------------------

if [[ "${1:-}" == "--check" ]]; then
    MODE="check"
    shift
fi

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
    usage
    exit 0
fi

if [[ $# -ne 1 ]]; then
    usage
    exit 2
fi

MODULE_PATH="$1"

if [[ "$MODULE_PATH" != /* ]]; then
    MODULE_PATH="$PROJECT_ROOT/$MODULE_PATH"
fi

MODULE_DIR="$(realpath -e "$MODULE_PATH")" \
    || die "Module directory does not exist"

case "$MODULE_DIR/" in
    "$PROJECT_ROOT/"*) ;;
    *) die "Module directory must be inside project root" ;;
esac

[[ -f "$MODULE_DIR/Makefile" ]] \
    || die "Module Makefile not found"

# --------------------------------------------------
# 检查工具链及内核源码
# --------------------------------------------------

log "Checking build environment"

[[ -f "$KDIR/Makefile" ]] \
    || die "Kernel source not found: $KDIR"

[[ -f "$KDIR/.config" ]] \
    || die "Kernel .config not found"

[[ -s "$KDIR/Module.symvers" ]] \
    || die "Module.symvers missing or empty"

[[ -x "${CROSS_COMPILE}gcc" ]] \
    || die "Cross compiler not found"

[[ -x "${CROSS_COMPILE}ld" ]] \
    || die "Cross linker not found"

command -v make >/dev/null \
    || die "make not found"

command -v file >/dev/null \
    || die "file command not found"

command -v modinfo >/dev/null \
    || die "modinfo not found"

command -v realpath >/dev/null \
    || die "realpath not found"

# --------------------------------------------------
# 检查内核配置
# --------------------------------------------------

grep -qx 'CONFIG_MODULES=y' "$KDIR/.config" \
    || die "CONFIG_MODULES is not enabled"

grep -qx 'CONFIG_MODVERSIONS=y' "$KDIR/.config" \
    || die "CONFIG_MODVERSIONS is not enabled"

awk '$2 == "module_layout" {found=1}
     END {exit !found}' "$KDIR/Module.symvers" \
    || die "module_layout not found in Module.symvers"

# --------------------------------------------------
# 检查内核版本
# --------------------------------------------------

UTS_HEADER="$KDIR/include/generated/utsrelease.h"

[[ -f "$UTS_HEADER" ]] \
    || die "utsrelease.h not found"

UTS_RELEASE="$(sed -n \
    's/^#define UTS_RELEASE "\(.*\)"/\1/p' \
    "$UTS_HEADER")"

STORED_RELEASE="$(cat "$KDIR/include/config/kernel.release")"

CALCULATED_RELEASE="$(make -s -C "$KDIR" \
    ARCH="$ARCH" \
    CROSS_COMPILE="$CROSS_COMPILE" \
    LOCALVERSION="$LOCALVERSION" \
    kernelrelease)"

[[ "$CALCULATED_RELEASE" == "$EXPECTED_RELEASE" ]] \
    || die "Calculated kernel release mismatch: $CALCULATED_RELEASE"

[[ "$UTS_RELEASE" == "$EXPECTED_RELEASE" ]] \
    || die "Generated UTS release mismatch: $UTS_RELEASE"

if [[ "$STORED_RELEASE" != "$EXPECTED_RELEASE" ]]; then
    warn "Stored kernel.release differs: $STORED_RELEASE"
    warn "Explicit LOCALVERSION will be used"
fi

# --------------------------------------------------
# 显示编译环境
# --------------------------------------------------

log "Project: $PROJECT_ROOT"
log "Module: $MODULE_DIR"
log "Kernel: $KDIR"
log "Architecture: $ARCH"
log "Compiler: $("${CROSS_COMPILE}gcc" --version | head -n 1)"
log "LOCALVERSION: $LOCALVERSION"
log "Kernel release: $CALCULATED_RELEASE"
log "Jobs: $JOBS"

# --------------------------------------------------
# 仅检查模式
# --------------------------------------------------

if [[ "$MODE" == "check" ]]; then
    log "Environment check passed"
    exit 0
fi

# --------------------------------------------------
# 编译外部内核模块
# --------------------------------------------------

log "Starting module build"

make -C "$KDIR" \
    M="$MODULE_DIR" \
    ARCH="$ARCH" \
    CROSS_COMPILE="$CROSS_COMPILE" \
    LOCALVERSION="$LOCALVERSION" \
    -j"$JOBS" \
    modules

# --------------------------------------------------
# 验证生成的 KO 文件
# --------------------------------------------------

mapfile -t KO_FILES < <(
    find "$MODULE_DIR" -maxdepth 1 -type f -name '*.ko' | sort
)

[[ ${#KO_FILES[@]} -gt 0 ]] \
    || die "No .ko files generated"

for KO in "${KO_FILES[@]}"; do

    FILE_DESC="$(file -b "$KO")"

    if ! grep -Eqi 'ARM aarch64|AArch64' <<< "$FILE_DESC"; then
        die "Incorrect module architecture: $KO"
    fi

    VERMAGIC="$(modinfo -F vermagic "$KO")"

    KO_RELEASE="${VERMAGIC%% *}"

    if [[ "$KO_RELEASE" != "$EXPECTED_RELEASE" ]]; then
        die "Module vermagic mismatch: $VERMAGIC"
    fi

    log "Module: $(basename "$KO")"
    log "Architecture: ARM64"
    log "Vermagic: $VERMAGIC"

    # MODVERSIONS 还要求每个导入符号的 CRC 匹配。这里只解析文件，不加载模块。
    if command -v modprobe >/dev/null; then
        IMPORTS="$(modprobe --show-modversions "$KO")" \
            || die "Cannot read module symbol versions: $KO"
        awk '
            NR == FNR { expected[$2] = tolower($1); next }
            NF == 2 {
                count++
                if (!($2 in expected) || tolower($1) != expected[$2]) {
                    print "[ERROR] Symbol version mismatch:", $2, $1, expected[$2]
                    bad++
                }
                if ($2 == "module_layout") layout = 1
            }
            END {
                if (!layout || bad) exit 1
                print "[INFO] Matched symbol versions:", count
            }
        ' "$KDIR/Module.symvers" - <<< "$IMPORTS" \
            || die "Check Module.symvers and rebuild the module"
    else
        warn "modprobe unavailable, symbol CRC check skipped"
    fi

done

log "Build and verification completed successfully"
