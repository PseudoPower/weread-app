#!/usr/bin/env bash
set -euo pipefail

# ---------------------------------------------------------------------------
# Real-Artifact 4-Way WeRead Plugin <-> ibreader Host ABI Matrix (ASan + UBSan)
#
# Independently archives & builds historical and current artifacts without
# EVER recompiling old code with new headers:
#   Hosts (ibreader):
#     - 5b51227 (pre-extension V1, 64 B ibr_host_t on 64-bit)
#     - f6c91c5 (extended-but-V1, 72 B ibr_host_t on 64-bit)
#     - HEAD    (current V2, 80 B ibr_host_t on 64-bit)
#   Plugins (weread-app libibr_weread):
#     - ec06418 (V1 plugin built against ibreader@f6c91c5 + libweread@e9f6744)
#     - WORKTREE (current V2 plugin built against current submodules)
# ---------------------------------------------------------------------------

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
IBREADER_DIR="$REPO_DIR/external/ibreader"
LIBWEREAD_DIR="$REPO_DIR/external/libweread"
INKBOOK_DIR="$IBREADER_DIR/external/inkbook"
SAMPLE_BOOK="$IBREADER_DIR/tests/testdata/sample_book.ikb"

if [ ! -f "$IBREADER_DIR/CMakeLists.txt" ] || [ ! -f "$LIBWEREAD_DIR/libweread/CMakeLists.txt" ]; then
    echo "ERROR: submodules external/ibreader and external/libweread must be initialized" >&2
    exit 1
fi
if [ ! -f "$INKBOOK_DIR/CMakeLists.txt" ] || [ ! -f "$SAMPLE_BOOK" ]; then
    echo "ERROR: external/ibreader/external/inkbook or sample_book.ikb missing" >&2
    exit 1
fi

CC_BIN="${CC:-cc}"
WORK_DIR="$(mktemp -d /tmp/wra_abi_matrix.XXXXXX)"
trap 'rm -rf "$WORK_DIR"' EXIT

echo "=== weread-app <-> ibreader Real-Artifact 4-Way ABI Matrix (ASan + UBSan) ==="
echo "Repo: $REPO_DIR"
echo "Work: $WORK_DIR"
echo "CC:   $CC_BIN"

build_host() {
    local name="$1"
    local commit="$2"
    local src_dir="$WORK_DIR/src_ibr_${name}"
    local bld_dir="$WORK_DIR/bld_ibr_${name}"

    if [ "$commit" = "WORKTREE" ]; then
        src_dir="$IBREADER_DIR"
    else
        mkdir -p "$src_dir"
        git -C "$IBREADER_DIR" archive "$commit" | tar -x -C "$src_dir"
    fi

    cmake -S "$src_dir" -B "$bld_dir" \
        -DIBR_SANITIZE=ON \
        -DIBR_BUILD_APPS=OFF \
        -DIBR_BUILD_TESTS=OFF \
        -DIBREADER_INKBOOK_DIR="$INKBOOK_DIR" \
        >/dev/null
    cmake --build "$bld_dir" --target ibr_pal_posix ibr_ui reader reader_app_adapters ikb_port ikb -j4 >/dev/null

    local inc_flags=(
        "-I$src_dir/libs/ui/include"
        "-I$src_dir/libs/pal/include"
        "-I$src_dir/libs/reader/include"
        "-I$INKBOOK_DIR/libs/ikb/include"
    )
    if [ -d "$src_dir/libs/core/include" ]; then
        inc_flags+=("-I$src_dir/libs/core/include")
    fi
    local san_flags=(
        -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow
        -fsanitize=address,undefined -fno-omit-frame-pointer -g
    )
    local extra_libs=()
    if [ -f "$bld_dir/libibr_core.a" ]; then
        extra_libs+=("$bld_dir/libibr_core.a")
    fi

    "$CC_BIN" "${san_flags[@]}" "${inc_flags[@]}" \
        "$SCRIPT_DIR/weread_abi_matrix_runner.c" \
        "$bld_dir/libibr_pal_posix.a" \
        "$bld_dir/libibr_ui.a" \
        ${extra_libs[@]+"${extra_libs[@]}"} \
        "$bld_dir/libreader.a" \
        "$bld_dir/libreader_app_adapters.a" \
        "$bld_dir/inkbook/libikb_port.a" \
        "$bld_dir/inkbook/libikb.a" \
        -pthread -lm -ldl \
        -o "$WORK_DIR/host_${name}"
}

build_weread_plugin() {
    local name="$1"
    local wra_commit="$2"
    local ibr_src="$3"
    local wr_commit="$4"
    local src_dir="$WORK_DIR/src_wra_${name}"
    local wr_dir="$WORK_DIR/src_wr_${name}"
    local bld_dir="$WORK_DIR/bld_wra_${name}"

    if [ "$wra_commit" = "WORKTREE" ]; then
        src_dir="$REPO_DIR"
    else
        mkdir -p "$src_dir"
        git -C "$REPO_DIR" archive "$wra_commit" | tar -x -C "$src_dir"
    fi

    if [ "$wr_commit" = "WORKTREE" ]; then
        wr_dir="$LIBWEREAD_DIR"
    else
        mkdir -p "$wr_dir"
        git -C "$LIBWEREAD_DIR" archive "$wr_commit" | tar -x -C "$wr_dir"
    fi

    cmake -S "$src_dir" -B "$bld_dir" \
        -DWRA_SANITIZE=ON \
        -DWRA_BUILD_PLUGIN=ON \
        -DWRA_BUILD_STANDALONE=OFF \
        -DWRA_BUILD_TESTS=OFF \
        -DWEREAD_APP_IBREADER_DIR="$ibr_src" \
        -DWEREAD_APP_LIBWEREAD_DIR="$wr_dir/libweread" \
        -DIBREADER_INKBOOK_DIR="$INKBOOK_DIR" \
        >/dev/null
    cmake --build "$bld_dir" --target ibr_weread -j4 >/dev/null
}

echo ""
echo "[1/3] Building isolated historical & current hosts + WeRead plugins (ASan + UBSan)..."
build_host "5b51227" "5b51227"
build_host "f6c91c5" "f6c91c5"
build_host "v2"      "WORKTREE"

build_weread_plugin "ec06418" "ec06418"  "$WORK_DIR/src_ibr_f6c91c5" "e9f6744"
build_weread_plugin "v2"      "WORKTREE" "$IBREADER_DIR"             "WORKTREE"

PLUG_V1="$(find "$WORK_DIR/bld_wra_ec06418" -maxdepth 1 -type f \( -name "*ibr_weread.so" -o -name "*ibr_weread.dylib" \) | head -n 1)"
PLUG_V2="$(find "$WORK_DIR/bld_wra_v2"      -maxdepth 1 -type f \( -name "*ibr_weread.so" -o -name "*ibr_weread.dylib" \) | head -n 1)"

if [ -z "$PLUG_V1" ] || [ -z "$PLUG_V2" ]; then
    echo "ERROR: failed to locate built libibr_weread plugin artifacts" >&2
    exit 1
fi

echo ""
echo "[2/3] Independent ABI Layout Probes:"
"$WORK_DIR/host_5b51227" probe "ibr@5b51227"
"$WORK_DIR/host_f6c91c5" probe "ibr@f6c91c5"
"$WORK_DIR/host_v2"      probe "ibr@HEAD(V2)"

echo ""
echo "[3/3] Running 4-Way Real-Artifact Matrix (ASan + UBSan):"

run_case() {
    local desc="$1"
    shift
    printf "  %-68s ... " "$desc"
    if "$@"; then
        echo "PASS"
    else
        echo "FAIL"
        exit 1
    fi
}

# 1. Old V1 host (f6c91c5) + Old V1 WeRead plugin (ec06418) [same-gen V1 control]
run_case "1.  Old host (f6c91c5 V1) + Old WeRead plugin (ec06418 V1) [control]" \
    "$WORK_DIR/host_f6c91c5" accept "$SAMPLE_BOOK" "$PLUG_V1" 0

# 2. Old V1 hosts (5b51227 64B & f6c91c5 72B) + New V2 WeRead plugin -> REJECT pre-init
run_case "2a. Old host (5b51227 V1) + New WeRead plugin (V2) -> REJECT pre-init" \
    "$WORK_DIR/host_5b51227" reject "$SAMPLE_BOOK" "$PLUG_V2"
run_case "2b. Old host (f6c91c5 V1) + New WeRead plugin (V2) -> REJECT pre-init" \
    "$WORK_DIR/host_f6c91c5" reject "$SAMPLE_BOOK" "$PLUG_V2"

# 3. New V2 host (30f5b51) + Old V1 WeRead plugin (ec06418) -> REJECT pre-init + mount V2 cleanly
run_case "3.  New host (V2) + Old WeRead plugin (ec06418 V1) -> REJECT + load V2" \
    "$WORK_DIR/host_v2" reject "$SAMPLE_BOOK" "$PLUG_V1" "$PLUG_V2"

# 4. New V2 host (30f5b51) + New V2 WeRead plugin -> PASS (2x mount/unload cycles, 0 leaks)
run_case "4.  New host (V2) + New WeRead plugin (V2) -> ACCEPT (2x cycles)" \
    "$WORK_DIR/host_v2" accept "$SAMPLE_BOOK" "$PLUG_V2" 1

echo ""
echo "ALL 5 REAL-ARTIFACT WEREAD<->IBREADER ABI MATRIX CASES PASSED UNDER ASan + UBSan!"
