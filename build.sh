#!/bin/bash
##
 # @file build.sh
 # @date 2026/11/30
 #
 # @brief X2000 (Ingenic Darwin 5.10 / X2000H, multi-product NAND & eMMC) SDK
 #        top-level build script.
 #
 # @note Principle 1: vendor/ is an immutable vendor baseline. We never edit files
 #       under vendor/; all product choices live in products/<product>.conf,
 #       configs/, and fs_overlay/, and are overlaid into the per-product build
 #       sandbox at sync time.
 #
 # @note Principle 2: everything compiles inside build/<product>/ (an isolated
 #       copy of vendor/), so multiple products never collide, the repository
 #       tree stays clean, and "git status" stays meaningful.
 #
 # @note Principle 3: relative paths only. Cross toolchains live in toolchains/
 #       (outside git) and are reached through relative symlinks, never /opt.
 #
 # @note Targets:
 #   env         Print product/build/toolchain environment
 #   toolchain   list | check | setup | clean | pack   (see toolchain_usage)
 #   sync        Copy vendor/ into build/<product>/ and overlay configs/ + dl/ + toolchains
 #   config      Run the product defconfig (text-mode configuration + stamp refresh)
 #   all         Full product build (uboot + buildroot + kernel + apps + module_test + images)
 #   uboot|kernel|buildroot|apps
 #               Single-module passthrough (run inside build/<product>/build)
 #   module_driver
 #               Rebuild only the kernel driver modules (module_driver)
 #   module_test Build & install standalone configs/module_test/<tool> CLIs into target rootfs
 #   fs          Refresh module_test + fs_overlay + extra libs and repack images
 #   release     Collect flashable artifacts into build/release/<output_name>/
 #   check       Self-test: toolchains, product config, wireless/vendor tree, host tools
 #   clean [all] Delete this product's build sandbox (+ release dir), or all under build/
 #
 # @note Environment variables:
 #   PRODUCT=x2000_minilite  product config under products/ (or pass -p <product>; e.g. -p darwin_v211)
 #   JOBS=N                  parallel build jobs (default: nproc)
 #   X2000_TOOLCHAINS_DIR=   override the toolchain directory (default: <repo>/toolchains)
 #   BR2_DL_CACHE=           optional extra offline Buildroot dl/ cache directory
 #                           (default tracked LFS cache: <repo>/configs/dl_cache)
 #   MISC_DUAL_SLOT_READY=1  mark both Slot A & B ready in factory misc.bin (default: 0, Slot A only)
 #
set -euo pipefail
umask 022

REPO_ROOT="$(cd "$(dirname "$0")" && pwd)"
BUILD_ROOT="$REPO_ROOT/build"         # parent of per-product sandboxes & release/ (gitignored)
VENDOR_DIR="$REPO_ROOT/vendor"        # immutable vendor baseline (git tracked)
CONFIGS_DIR="$REPO_ROOT/configs"      # our product configs & tracked dl_cache (git tracked)
PRODUCTS_DIR="$REPO_ROOT/products"    # product descriptions (git tracked)
SCRIPTS_DIR="$REPO_ROOT/scripts"
TOOLCHAINS_DIR="${X2000_TOOLCHAINS_DIR:-$REPO_ROOT/toolchains}"

PRODUCT="${PRODUCT:-x2000_minilite}"
JOBS="${JOBS:-$(nproc)}"
BUILD_DIR="$BUILD_ROOT/$PRODUCT"
REL_DIR="$BUILD_ROOT/release/$PRODUCT"

# Verified SHA-256 digests of required offline Buildroot archives in configs/dl_cache/ (Git LFS).
E2FSPROGS_1455_TGZ_SHA256="91e72a2f6fee21b89624d8ece5a4b3751a17b28775d32cd048921050b4760ed9"
HOSTAPD_29_TGZ_SHA256="881d7d6a90b2428479288d64233151448f8990ab4958e0ecaca7eeb3c9db2bd7"
IW_53_TXZ_SHA256="04afe857bc8dea67e461946de30ae1b012954b6965839c5c3fda7d0ed15505d5"

##
 # @brief Print an error message and abort.
 #
die() { echo "ERROR: $*" >&2; exit 1; }
# End-func die

##
 # @brief Print an informational message.
 #
info() { echo "==> $*"; }
# End-func info

##
 # @brief Print usage.
 #
usage() {
    cat <<'EOF'
Usage: ./build.sh [-p <product>] [-j N] <target> [target-args...]
       ./build.sh <target> [-p <product>] [-j N] [-h]

Targets:
  env                     print product / toolchain / sandbox environment
  toolchain <sub>         list | check | setup | clean | pack
  sync                    copy vendor/ into build/<product>/, overlay configs/, link toolchains
  config                  apply the product defconfig (text mode, no GUI)
  all                     full product build (uboot + buildroot + kernel + apps + module_test + images)
  uboot | kernel | buildroot | apps
                          build one module only
  module_driver           rebuild only the kernel driver modules (module_driver)
  module_test [tool ...]  build & install standalone configs/module_test/ CLIs into rootfs target
  fs                      refresh module_test + fs_overlay and repack filesystem images
  release                 collect flashable artifacts into build/release/<output_name>/
  check                   self-test the whole setup
  clean [all]             delete build/<product>/ (+ release dir), or "clean all" for entire build/

Options:
  -p <product>   product config name under products/ (default: x2000_minilite; e.g. -p darwin_v211)
  -j <N>         parallel jobs (default: nproc)
  -h, --help     this help

Examples:
  ./build.sh check
  ./build.sh all && ./build.sh release
  ./build.sh module_test && ./build.sh fs
  ./build.sh -p darwin_v211 all && ./build.sh -p darwin_v211 release
  ./build.sh clean -p x2000_minilite
EOF
}
# End-func usage

##
 # @brief Load products/<product>.conf into the shell environment.
 #
 # @note The conf file is plain KEY=VALUE so it can be sourced by bash and also
 #       read by scripts; it is the single source of truth for a product.
 #
load_product() {
    local f="$PRODUCTS_DIR/$PRODUCT.conf"
    [ -f "$f" ] || die "product config not found: $f"
    # shellcheck disable=SC1090
    . "$f"

    : "${PRODUCT_NAME:=$PRODUCT}"
    : "${CHIP:=x2000h}"
    : "${MEDIA:=nand}"
    : "${WIRELESS_DIR:=}"
    : "${APP_CONFIG:=x2000_darwin_v20_5.10_nand_factory_defconfig}"
    : "${ROOTFS_CONFIG:=buildroot_x2000_510_wifi_common_defconfig}"
    : "${KERNEL_DIR:=vendor/kernel/kernel}"
    : "${KERNEL_CONFIG:=x2000_module_base_linux_sfc_nand_defconfig}"
    : "${UBOOT_CONFIG:=x2000_base_xImage_sfc_nand}"
    : "${TOOLCHAINS:=mips-gcc720-glibc229 mips-gcc930-glibc228}"
    : "${FS_OVERLAY:=fs_overlay/common}"
    : "${MODULE_TEST:=n}"
    : "${OTA:=n}"
    : "${OUTPUT_NAME:=$PRODUCT}"
    : "${ROOT_PASSWORD:=}"
    : "${ROOT_PASSWORD_SALT:=$PRODUCT}"
    : "${ROOTFS_SIZE:=}"
    : "${APP_SIZE:=}"
    : "${APP_PART_MAX:=}"
    : "${RESOURCE_SIZE:=}"
    : "${RESOURCE_PART_MAX:=}"
    : "${MANUFACTURER_SIZE:=}"
    : "${LOGO_SRC:=}"
    : "${LOGO_SIZE:=2M}"

    BUILD_DIR="$BUILD_ROOT/$PRODUCT"
    REL_DIR="$BUILD_ROOT/release/$OUTPUT_NAME"
}
# End-func load_product

##
 # @brief Print the environment.
 #
do_env() {
    load_product
    echo "repository root : $REPO_ROOT"
    echo "build sandbox   : $BUILD_DIR"
    echo "vendor tree     : $VENDOR_DIR  ($(du -sh "$VENDOR_DIR" 2>/dev/null | cut -f1 || echo 'not imported'))"
    echo "product         : $PRODUCT  ($PRODUCTS_DIR/$PRODUCT.conf)"
    echo "chip / media    : $CHIP / $MEDIA"
    [ -n "$WIRELESS_DIR" ] && echo "wireless dir    : $WIRELESS_DIR"
    echo "app defconfig   : $APP_CONFIG"
    echo "kernel          : $KERNEL_DIR  config=$KERNEL_CONFIG"
    echo "uboot config    : $UBOOT_CONFIG"
    echo "buildroot cfg   : $ROOTFS_CONFIG"
    echo "fs overlay      : $FS_OVERLAY"
    echo "module_test     : $MODULE_TEST"
    echo "OTA             : $OTA"
    if [ "$MEDIA" = "emmc" ]; then
        echo "emmc sizes      : rootfs=${ROOTFS_SIZE:-auto} app=${APP_SIZE:-256M} resource=${RESOURCE_SIZE:-256M} manufacturer=${MANUFACTURER_SIZE:-16M}"
    fi
    if [ -n "${ROOT_PASSWORD:-}" ]; then
        echo "root login      : root + password from products/$PRODUCT.conf (SHA-512, salt=$ROOT_PASSWORD_SALT)"
    else
        echo "root login      : root without password (set ROOT_PASSWORD in products/$PRODUCT.conf)"
    fi
    echo "toolchains dir  : $TOOLCHAINS_DIR"
    echo "toolchains need : $TOOLCHAINS"
    echo "jobs            : $JOBS"
    echo "release dir     : $REL_DIR"
}
# End-func do_env

##
 # @brief Map a repository-relative vendor path to its sandbox location.
 #
 # @note vendor/kernel/kernel -> kernel/kernel : inside build/<product>/ the
 #       vendor tree sits at the sandbox root, without the "vendor/" prefix.
 #
 # @param $1 repository-relative path (e.g. vendor/kernel/kernel)
 #
sb_path() { printf '%s' "${1#vendor/}"; }
# End-func sb_path

##
 # @brief Verify the source prerequisites (vendor tree, toolchains).
 #
require_vendor() {
    [ -d "$VENDOR_DIR/build" ] || die "vendor tree missing ($VENDOR_DIR). Run scripts/prune_vendor.sh first."
    [ -d "$VENDOR_DIR/kernel/kernel" ] || die "vendor kernel tree missing ($VENDOR_DIR/kernel/kernel)."
    [ -d "$TOOLCHAINS_DIR" ] || die "toolchain dir missing ($TOOLCHAINS_DIR)."
}
# End-func require_vendor

##
 # @brief Print toolchain usage.
 #
toolchain_usage() {
    cat <<'EOF'
Usage: ./build.sh toolchain <sub>

  list    show which toolchains the product needs, what is present, what is extracted
  check   verify sha256 against MANIFEST.sha256, verify gcc version, compile a smoke test
  setup   extract the toolchain archives into <repo>/toolchains/ (idempotent)
  clean   delete the extracted toolchain trees (archives are kept)
  pack    (re)create the archives from the original vendor SDK tree
EOF
}
# End-func toolchain_usage

##
 # @brief Verify one toolchain archive against the manifest and its expected gcc version.
 #
 # @param $1 toolchain name, e.g. mips-gcc720-glibc229
 # @return 0 when the archive is present and, when extracted, usable
 #
toolchain_check_one() {
    local t="$1"
    local arch="$TOOLCHAINS_DIR/$t.tar.xz"
    local dir="$TOOLCHAINS_DIR/$t"
    local want_gcc
    case "$t" in
        mips-gcc720-glibc229) want_gcc="7.2.0" ;;
        mips-gcc930-glibc228) want_gcc="9.3.0" ;;
        *)                    want_gcc="" ;;
    esac

    if [ ! -f "$arch" ]; then
        echo "  [MISS] $t.tar.xz   -> put the archive into $TOOLCHAINS_DIR/"
        return 1
    fi

    local want_sha got_sha
    want_sha="$(awk -v n="$t" '$1==n {print $3}' "$TOOLCHAINS_DIR/MANIFEST.sha256" 2>/dev/null || true)"
    got_sha="$(sha256sum "$arch" | cut -d' ' -f1)"
    if [ -n "$want_sha" ] && [ "$want_sha" != "$got_sha" ]; then
        echo "  [FAIL] $t.tar.xz  sha256 mismatch"
        echo "         expect $want_sha"
        echo "         actual $got_sha"
        return 1
    fi

    if [ ! -x "$dir/bin/mips-linux-gnu-gcc" ]; then
        echo "  [OK  ] $t.tar.xz  sha256 ok, not extracted yet -> run: ./build.sh toolchain setup"
        return 0
    fi

    local ver
    ver="$("$dir/bin/mips-linux-gnu-gcc" -dumpversion 2>/dev/null || echo '?')"
    if [ -n "$want_gcc" ] && [ "$ver" != "$want_gcc" ]; then
        echo "  [WARN] $t extracted, gcc $ver (expected $want_gcc)"
        return 1
    fi
    # smoke test: compile and link a trivial mips program
    local tmp; tmp="$(mktemp -d)"
    printf '#include <stdio.h>\nint main(void){puts("tc-ok");return 0;}\n' > "$tmp/t.c"
    if "$dir/bin/mips-linux-gnu-gcc" "$tmp/t.c" -o "$tmp/t" >/dev/null 2>&1 && file "$tmp/t" | grep -q "MIPS"; then
        echo "  [ OK ] $t  gcc $ver  smoke test passed"
        rm -rf "$tmp"; return 0
    fi
    echo "  [FAIL] $t  smoke test failed (cannot build a MIPS binary)"
    rm -rf "$tmp"; return 1
}
# End-func toolchain_check_one

##
 # @brief toolchain list / check / setup / clean / pack.
 #
do_toolchain() {
    load_product
    local sub="${1:-list}"
    local rc=0
    case "$sub" in
        list)
            echo "product     : $PRODUCT"
            echo "needs       : $TOOLCHAINS"
            echo "directory   : $TOOLCHAINS_DIR"
            echo
            local t
            for t in $TOOLCHAINS; do
                local arch="$TOOLCHAINS_DIR/$t.tar.xz"
                local dir="$TOOLCHAINS_DIR/$t"
                printf '  %-26s archive:%-5s extracted:%-5s\n' "$t" \
                    "$([ -f "$arch" ] && echo yes || echo NO)" \
                    "$([ -d "$dir" ] && echo yes || echo NO)"
            done
            ;;
        check)
            echo "checking toolchains for product '$PRODUCT' ..."
            local t
            for t in $TOOLCHAINS; do toolchain_check_one "$t" || rc=1; done
            [ "$rc" = 0 ] && echo "toolchains: OK" || echo "toolchains: PROBLEMS FOUND (see above)"
            ;;
        setup)
            local t
            for t in $TOOLCHAINS; do
                local arch="$TOOLCHAINS_DIR/$t.tar.xz"
                local dir="$TOOLCHAINS_DIR/$t"
                [ -f "$arch" ] || { echo "  [skip] $t.tar.xz not present"; rc=1; continue; }
                if [ -d "$dir" ] && [ -x "$dir/bin/mips-linux-gnu-gcc" ]; then
                    echo "  [skip] $t already extracted"
                    continue
                fi
                echo "  [x] extracting $t ..."
                tar xf "$arch" -C "$TOOLCHAINS_DIR"
            done
            [ "$rc" = 0 ] && echo "toolchains: setup done" || echo "toolchains: incomplete (missing archives, see above)"
            ;;
        clean)
            local t
            for t in $TOOLCHAINS; do
                [ -d "$TOOLCHAINS_DIR/$t" ] && rm -rf "$TOOLCHAINS_DIR/$t" && echo "  removed $t"
            done
            ;;
        pack)
            if [ -x "$TOOLCHAINS_DIR/pack_toolchains.sh" ]; then
                SRC="${SRC:-}" "$TOOLCHAINS_DIR/pack_toolchains.sh"
            else
                die "pack_toolchains.sh not found in $TOOLCHAINS_DIR"
            fi
            ;;
        *)
            toolchain_usage; exit 1
            ;;
    esac
    exit "$rc"
}
# End-func do_toolchain

##
 # @brief Recursively overlay <src_base>/common/ then <src_base>/<PRODUCT>/ into <dst>.
 #
 # @param $1 source base directory under configs/
 # @param $2 destination directory inside $BUILD_DIR
 # @param $@ optional extra rsync arguments (e.g. --exclude='/patches')
 #
overlay_tree() {
    local src_base="$1"
    local dst="$2"
    shift 2
    local layer src
    for layer in common "$PRODUCT"; do
        src="$src_base/$layer"
        if [ -d "$src" ]; then
            info "overlaying ${src#$REPO_ROOT/} -> ${dst#$BUILD_DIR/}"
            mkdir -p "$dst"
            rsync -a "$@" "$src/" "$dst/"
        fi
    done
}
# End-func overlay_tree

##
 # @brief Inject offline Buildroot dl/ tarballs into the sandbox without touching vendor/.
 #
 # @note Syncs $CONFIGS_DIR/dl_cache (Git LFS tracked), optional $REPO_ROOT/dl_cache,
 #       and optional $BR2_DL_CACHE into $BUILD_DIR/buildroot/buildroot/dl/.
 #       Supports both per-package subdir (<pkg>/<archive>) and flat (<archive>)
 #       layouts, and adapts sandbox e2fsprogs.{mk,hash} once (zero churn on repeat
 #       syncs) when e2fsprogs-1.45.5.tar.gz is used instead of .tar.xz.
 #
sync_offline_dl() {
    local br_root="$BUILD_DIR/buildroot/buildroot"
    local br_dl="$br_root/dl"
    mkdir -p "$br_dl"

    local cache_dir
    for cache_dir in "$CONFIGS_DIR/dl_cache" "$REPO_ROOT/dl_cache" "${BR2_DL_CACHE:-}"; do
        [ -n "$cache_dir" ] || continue
        [ -d "$cache_dir" ] || continue
        if [ -n "$(ls -A "$cache_dir" 2>/dev/null)" ]; then
            info "injecting offline Buildroot dl cache: ${cache_dir#$REPO_ROOT/} -> buildroot/buildroot/dl"
            rsync -a "$cache_dir/" "$br_dl/"
        fi
    done

    # Normalize flat <br_dl>/<archive> into <br_dl>/<pkg>/<archive> if needed
    local pkg arch
    for spec in \
        "e2fsprogs:e2fsprogs-1.45.5.tar.xz" \
        "e2fsprogs:e2fsprogs-1.45.5.tar.gz" \
        "hostapd:hostapd-2.9.tar.gz" \
        "iw:iw-5.3.tar.xz" \
        "dosfstools:dosfstools-4.1.tar.xz" \
        "gptfdisk:gptfdisk-1.0.4.tar.gz" \
        "popt:popt-1.16.tar.gz" \
        "mmc-utils:mmc-utils-d40ec535b9d4e4c974e8c2fbfb422cd0348cc5e8.tar.gz" \
        "haveged:haveged-1.9.8.tar.gz"; do
        pkg="${spec%%:*}"
        arch="${spec#*:}"
        if [ ! -f "$br_dl/$pkg/$arch" ] && [ -f "$br_dl/$arch" ]; then
            mkdir -p "$br_dl/$pkg"
            cp -f "$br_dl/$arch" "$br_dl/$pkg/$arch"
        fi
    done

    # Offline e2fsprogs 1.45.5 (.tar.gz -> sandbox e2fsprogs.{mk,hash}, idempotent)
    local e2fs_mk="$br_root/package/e2fsprogs/e2fsprogs.mk"
    local e2fs_hash="$br_root/package/e2fsprogs/e2fsprogs.hash"
    local vendor_e2fs_mk="$VENDOR_DIR/buildroot/buildroot/package/e2fsprogs/e2fsprogs.mk"
    local vendor_e2fs_hash="$VENDOR_DIR/buildroot/buildroot/package/e2fsprogs/e2fsprogs.hash"
    if [ -f "$br_dl/e2fsprogs/e2fsprogs-1.45.5.tar.xz" ] || [ -f "$br_dl/e2fsprogs-1.45.5.tar.xz" ]; then
        if [ -f "$e2fs_mk" ] && grep -q 'e2fsprogs-\$(E2FSPROGS_VERSION)\.tar\.gz' "$e2fs_mk"; then
            [ -f "$vendor_e2fs_mk" ] && cp -f "$vendor_e2fs_mk" "$e2fs_mk"
            [ -f "$vendor_e2fs_hash" ] && cp -f "$vendor_e2fs_hash" "$e2fs_hash"
        fi
    elif [ -f "$e2fs_mk" ] && grep -q '^E2FSPROGS_VERSION = 1\.45\.5$' "$e2fs_mk"; then
        local tgz_src=""
        if [ -f "$br_dl/e2fsprogs/e2fsprogs-1.45.5.tar.gz" ]; then
            tgz_src="$br_dl/e2fsprogs/e2fsprogs-1.45.5.tar.gz"
        elif [ -f "$br_dl/e2fsprogs-1.45.5.tar.gz" ]; then
            tgz_src="$br_dl/e2fsprogs-1.45.5.tar.gz"
        fi
        if [ -n "$tgz_src" ]; then
            local got_sha
            got_sha="$(sha256sum "$tgz_src" | cut -d' ' -f1)"
            if [ "$got_sha" = "$E2FSPROGS_1455_TGZ_SHA256" ]; then
                local patched=0
                if grep -q 'e2fsprogs-\$(E2FSPROGS_VERSION)\.tar\.xz' "$e2fs_mk"; then
                    sed -i 's/e2fsprogs-\$(E2FSPROGS_VERSION)\.tar\.xz/e2fsprogs-$(E2FSPROGS_VERSION).tar.gz/' "$e2fs_mk"
                    patched=1
                fi
                if [ -f "$e2fs_hash" ] && ! grep -q 'e2fsprogs-1\.45\.5\.tar\.gz' "$e2fs_hash"; then
                    printf 'sha256  %s  e2fsprogs-1.45.5.tar.gz\n' "$got_sha" >> "$e2fs_hash"
                    patched=1
                fi
                if [ "$patched" = "1" ]; then
                    info "adapted sandbox e2fsprogs.{mk,hash} for offline e2fsprogs-1.45.5.tar.gz"
                fi
            else
                echo "  [warn] $tgz_src sha256 mismatch ($got_sha), leaving e2fsprogs.mk unchanged"
            fi
        fi
    fi
}
# End-func sync_offline_dl

##
 # @brief Record all sandbox-relative paths currently overlaid from configs/ for $PRODUCT.
 #
 # @param $1 output manifest file path (sorted, unique)
 #
collect_overlay_manifest() {
    local out_file="$1"
    local tmp_f="${out_file}.raw"
    : > "$tmp_f"
    local layer src k_rel
    k_rel="$(sb_path "$KERNEL_DIR")"

    for layer in common "$PRODUCT"; do
        src="$CONFIGS_DIR/build/$layer"
        if [ -d "$src" ]; then
            find "$src" -path "$src/patches" -prune -o \( -type f -o -type l \) -printf '%P\n' \
                | awk 'NF {print "build/" $0}' >> "$tmp_f"
        fi
        src="$CONFIGS_DIR/build/$layer/patches"
        if [ -d "$src" ]; then
            find "$src" \( -type f -o -type l \) -printf '%P\n' \
                | awk 'NF {print "buildroot/buildroot_patch/patchs/" $0}' >> "$tmp_f"
        fi
        src="$CONFIGS_DIR/kernel/$layer"
        if [ -d "$src" ]; then
            find "$src" \( -type f -o -type l \) -printf '%P\n' \
                | awk -v p="${k_rel}/" 'NF {print p $0}' >> "$tmp_f"
        fi
        src="$CONFIGS_DIR/uboot/$layer"
        if [ -d "$src" ]; then
            find "$src" \( -type f -o -type l \) -printf '%P\n' \
                | awk 'NF {print "bootloader/uboot-x2000/" $0}' >> "$tmp_f"
        fi
        src="$CONFIGS_DIR/module_driver/$layer"
        if [ -d "$src" ]; then
            find "$src" \( -type f -o -type l \) -printf '%P\n' \
                | awk 'NF {print "module_driver/" $0}' >> "$tmp_f"
        fi
        src="$CONFIGS_DIR/third_party/$layer"
        if [ -d "$src" ]; then
            find "$src" \( -type f -o -type l \) -printf '%P\n' \
                | awk 'NF {print "third_party/" $0}' >> "$tmp_f"
        fi
    done

    LC_ALL=C sort -u "$tmp_f" > "$out_file"
    rm -f "$tmp_f"
}
# End-func collect_overlay_manifest

##
 # @brief Remove immediate compiled object artifacts when an overlay source is added/reverted.
 #
 # @param $1 sandbox-relative source path
 #
purge_overlay_build_artifacts() {
    local rel="$1"
    case "$rel" in
        *.c|*.S|*.s|*.cpp|*.cc)
            local base="${rel%.*}"
            rm -f "$BUILD_DIR/${base}.o" \
                  "$BUILD_DIR/$(dirname "$base")/.$(basename "$base").o.cmd"
            case "$rel" in
                module_driver/*)
                    local md_sub="${base#module_driver/}"
                    local md_bdir="$BUILD_DIR/$(sb_path "$KERNEL_DIR")/module_drivers/drivers/md_builtin/src"
                    rm -f "$md_bdir/${md_sub}.o" \
                          "$md_bdir/$(dirname "$md_sub")/.$(basename "$md_sub").o.cmd"
                    ;;
                third_party/usb_mtp/src/*)
                    rm -f "$BUILD_DIR/third_party/usb_mtp/obj/$(basename "$base").o" \
                          "$BUILD_DIR/third_party/usb_mtp/umtprd"
                    ;;
            esac
            ;;
        buildroot/buildroot_patch/patchs/*/*)
            local pkg="${rel#buildroot/buildroot_patch/patchs/}"
            pkg="${pkg%%/*}"
            if [ -n "$pkg" ]; then
                info "buildroot patch changed -> purging build/${pkg}-* for re-patch"
                rm -rf "$BUILD_DIR/buildroot/buildroot/output/build/${pkg}-"[0-9]* \
                       "$BUILD_DIR/buildroot/buildroot/output/build/host-${pkg}-"[0-9]*
            fi
            ;;
    esac
}
# End-func purge_overlay_build_artifacts

##
 # @brief Copy vendor/ into the per-product sandbox, reconcile overlay_manifest.txt,
 #        overlay configs/, inject offline dl/, and link the toolchains.
 #
 # @note Tracks overlaid paths in $BUILD_DIR/.stamps/overlay_manifest.txt so
 #       removing/reverting an overlay restores vendor/ with a fresh mtime (or
 #       deletes newly-added orphan files/patches) without requiring "clean" and
 #       without wiping incremental build objects (such as third_party/usb_mtp/obj/).
 #
sync_sources() {
    require_vendor
    load_product

    command -v rsync >/dev/null || die "rsync not found"

    local stamps="$BUILD_DIR/.stamps"
    mkdir -p "$BUILD_DIR" "$stamps"

    local old_manifest="$stamps/overlay_manifest.txt"
    local new_manifest="$stamps/overlay_manifest.new"
    local reverted_file="$stamps/reverted_overlays.txt"
    local rsync_excl="$stamps/vendor_rsync.exclude"

    collect_overlay_manifest "$new_manifest"

    # Prune reverted_overlays.txt entries that are now overlaid again or absent in vendor/
    if [ -f "$reverted_file" ]; then
        local rev_tmp="$stamps/reverted_overlays.new"
        : > "$rev_tmp"
        local rpath
        while IFS= read -r rpath || [ -n "$rpath" ]; do
            [ -n "$rpath" ] || continue
            if grep -Fxq -- "$rpath" "$new_manifest"; then
                continue
            fi
            if [ -e "$VENDOR_DIR/$rpath" ] || [ -L "$VENDOR_DIR/$rpath" ]; then
                printf '%s\n' "$rpath" >> "$rev_tmp"
            fi
        done < "$reverted_file"
        mv -f "$rev_tmp" "$reverted_file"
    fi

    # Reconcile paths present in previous overlay_manifest.txt that are no longer overlaid
    if [ -f "$old_manifest" ]; then
        local stale_rel
        while IFS= read -r stale_rel || [ -n "$stale_rel" ]; do
            [ -n "$stale_rel" ] || continue
            if [ -e "$VENDOR_DIR/$stale_rel" ] || [ -L "$VENDOR_DIR/$stale_rel" ]; then
                info "overlay reverted -> restoring vendor/$stale_rel (refreshing mtime)"
                mkdir -p "$(dirname "$BUILD_DIR/$stale_rel")"
                cp -fd --preserve=mode "$VENDOR_DIR/$stale_rel" "$BUILD_DIR/$stale_rel"
                [ -L "$BUILD_DIR/$stale_rel" ] || touch "$BUILD_DIR/$stale_rel"
                printf '%s\n' "$stale_rel" >> "$reverted_file"
            else
                if [ -e "$BUILD_DIR/$stale_rel" ] || [ -L "$BUILD_DIR/$stale_rel" ]; then
                    info "overlay removed -> deleting orphan $stale_rel"
                    rm -f "$BUILD_DIR/$stale_rel"
                    rmdir --ignore-fail-on-non-empty -p "$(dirname "$BUILD_DIR/$stale_rel")" 2>/dev/null || true
                    mkdir -p "$BUILD_DIR"
                fi
            fi
            purge_overlay_build_artifacts "$stale_rel"
        done < <(LC_ALL=C comm -23 "$old_manifest" "$new_manifest")

        if [ -f "$reverted_file" ]; then
            LC_ALL=C sort -u -o "$reverted_file" "$reverted_file"
        fi

        # Drop stale vendor .o when a brand-new source overlay is added to an existing sandbox
        local added_rel
        while IFS= read -r added_rel || [ -n "$added_rel" ]; do
            [ -n "$added_rel" ] || continue
            purge_overlay_build_artifacts "$added_rel"
        done < <(LC_ALL=C comm -13 "$old_manifest" "$new_manifest")
    fi

    # Exclude active overlays, reverted-mtime vendor files, and already-patched
    # sandbox e2fsprogs.{mk,hash} so vendor/ rsync never churns or backdates them.
    {
        printf '/.git\n'
        sed 's/[][*?\\]/\\&/g; s|^|/|' "$new_manifest"
        if [ -f "$reverted_file" ]; then
            sed 's/[][*?\\]/\\&/g; s|^|/|' "$reverted_file"
        fi
        local sb_e2mk="$BUILD_DIR/buildroot/buildroot/package/e2fsprogs/e2fsprogs.mk"
        local sb_e2hash="$BUILD_DIR/buildroot/buildroot/package/e2fsprogs/e2fsprogs.hash"
        if [ -f "$sb_e2mk" ] && [ -f "$sb_e2hash" ] && \
           grep -q 'e2fsprogs-\$(E2FSPROGS_VERSION)\.tar\.gz' "$sb_e2mk" && \
           grep -q 'e2fsprogs-1\.45\.5\.tar\.gz' "$sb_e2hash"; then
            printf '/buildroot/buildroot/package/e2fsprogs/e2fsprogs.mk\n'
            printf '/buildroot/buildroot/package/e2fsprogs/e2fsprogs.hash\n'
        fi
    } > "$rsync_excl"

    info "syncing vendor tree -> $BUILD_DIR"
    rsync -a --exclude-from="$rsync_excl" "$VENDOR_DIR/" "$BUILD_DIR/"

    # The vendor framework copies finished images into build/output/.
    # Only its "all" target creates that directory, so we create it here for the
    # single-module targets as well; clean up any stray non-directory file first.
    if [ -e "$BUILD_DIR/build/output" ] && [ ! -d "$BUILD_DIR/build/output" ]; then
        info "removing stray file build/output (leftover of an aborted run)"
        rm -f "$BUILD_DIR/build/output"
    fi
    mkdir -p "$BUILD_DIR/build/output"

    # 1) configs/build/ -> $BUILD_DIR/build/ (excluding patches/), plus
    #    configs/build/{common,$PRODUCT}/patches/ -> $BUILD_DIR/buildroot/buildroot_patch/patchs/
    #    without --delete so existing vendor Buildroot patches stay intact.
    overlay_tree "$CONFIGS_DIR/build" "$BUILD_DIR/build" --exclude='/patches' --exclude='/patches/**'
    local layer patch_src
    local patch_hash_new="$stamps/buildroot_patches.sha256.new"
    local patch_hash_old="$stamps/buildroot_patches.sha256"
    : > "$patch_hash_new"
    for layer in common "$PRODUCT"; do
        patch_src="$CONFIGS_DIR/build/$layer/patches"
        if [ -d "$patch_src" ]; then
            info "overlaying ${patch_src#$REPO_ROOT/} -> buildroot/buildroot_patch/patchs"
            mkdir -p "$BUILD_DIR/buildroot/buildroot_patch/patchs"
            rsync -a "$patch_src/" "$BUILD_DIR/buildroot/buildroot_patch/patchs/"
            (cd "$patch_src" && find . -type f -print0 | LC_ALL=C sort -z | xargs -0 -r sha256sum) \
                | sed "s|  \./|  ${layer}:|" >> "$patch_hash_new"
        fi
    done
    if [ -f "$patch_hash_old" ] && ! cmp -s "$patch_hash_old" "$patch_hash_new"; then
        local chg_line chg_pkg
        while IFS= read -r chg_line || [ -n "$chg_line" ]; do
            chg_pkg="${chg_line#*  *:}"
            chg_pkg="${chg_pkg%%/*}"
            [ -n "$chg_pkg" ] && purge_overlay_build_artifacts "buildroot/buildroot_patch/patchs/${chg_pkg}/changed.patch"
        done < <(LC_ALL=C sort -u "$patch_hash_old" "$patch_hash_new" | uniq -u)
    fi
    mv -f "$patch_hash_new" "$patch_hash_old"

    # 2) configs/kernel/ -> $BUILD_DIR/<KERNEL_DIR>/ (full recursive subtree)
    overlay_tree "$CONFIGS_DIR/kernel" "$BUILD_DIR/$(sb_path "$KERNEL_DIR")"

    # 3) configs/uboot/ -> $BUILD_DIR/bootloader/uboot-x2000/ (full recursive subtree)
    overlay_tree "$CONFIGS_DIR/uboot" "$BUILD_DIR/bootloader/uboot-x2000"

    # 4) configs/module_driver/ -> $BUILD_DIR/module_driver/ (full recursive subtree)
    overlay_tree "$CONFIGS_DIR/module_driver" "$BUILD_DIR/module_driver"

    # 4b) Mirror migrated display/core module_driver subtrees into kernel md_builtin/src/
    #     (keeps configs/module_driver/ as the single source of truth; preserves .o/.cmd)
    local md_builtin_dir="$BUILD_DIR/$(sb_path "$KERNEL_DIR")/module_drivers/drivers/md_builtin"
    if [ -f "$md_builtin_dir/Makefile" ]; then
        info "syncing module_driver display/core subtrees -> kernel/module_drivers/drivers/md_builtin/src"
        local md_sub
        for md_sub in \
            "include" \
            "drivers/utils" \
            "drivers/rmem_manager" \
            "soc/x2000_510/rotator" \
            "soc/x2000_510/fb_layer_mixer" \
            "soc/x2000_510/fb" \
            "soc/x2000_510/mipi_dsi" \
            "devices/lcd/x2000/lcd_sy049wdm01"; do
            if [ -d "$BUILD_DIR/module_driver/$md_sub" ]; then
                mkdir -p "$md_builtin_dir/src/$md_sub"
                rsync -a --delete \
                    --exclude='*.o' \
                    --exclude='.*.cmd' \
                    --exclude='*.ko' \
                    --exclude='*.mod' \
                    --exclude='*.mod.c' \
                    --exclude='*.mod.o' \
                    --exclude='.tmp_versions' \
                    --exclude='*.symvers' \
                    --exclude='modules.order' \
                    --exclude='*.d' \
                    --exclude='.depend' \
                    "$BUILD_DIR/module_driver/$md_sub/" "$md_builtin_dir/src/$md_sub/"
            fi
        done
        local stale_dir stale_mod
        for stale_dir in \
            "$BUILD_DIR/module_driver/output" \
            "$BUILD_DIR/buildroot/buildroot/output/target/module_driver"; do
            [ -d "$stale_dir" ] || continue
            for stale_mod in \
                utils soc_utils rmem_manager soc_rotator \
                soc_fb_layer_mixer soc_fb lcd_sy049wdm01; do
                rm -f "$stale_dir/${stale_mod}.ko" "$stale_dir/${stale_mod}.sh"
            done
        done
    fi

    # 5) configs/third_party/ -> $BUILD_DIR/third_party/ (layered: common -> $PRODUCT;
    #    overlay_manifest.txt reconciles reverts without wiping compiled umtprd objects)
    overlay_tree "$CONFIGS_DIR/third_party" "$BUILD_DIR/third_party"

    mv -f "$new_manifest" "$old_manifest"

    # 6) Offline Buildroot dl/ injection (keeps vendor/ untouched)
    sync_offline_dl

    link_toolchains
    info "sync done"
}
# End-func sync_sources

##
 # @brief Make the vendor-expected toolchain paths resolve inside the sandbox.
 #
 # @note The vendor Makefiles reference the toolchains through paths relative to
 #       the SDK root and to buildroot/, so we only need relative symlinks here.
 #       Nothing is copied and nothing outside the repository is used.
 #
link_toolchains() {
    load_product
    local linkdir="$BUILD_DIR/tools/toolchains"
    mkdir -p "$linkdir"
    local t
    for t in $TOOLCHAINS; do
        local dir="$TOOLCHAINS_DIR/$t"
        if [ ! -d "$dir" ]; then
            echo "  [warn] toolchain not extracted: $t (run: ./build.sh toolchain setup)"
            continue
        fi
        ln -sfn "$(realpath --relative-to="$linkdir" "$dir")" "$linkdir/$t"
    done
}
# End-func link_toolchains

##
 # @brief Run vendor make target(s) inside the sandbox (no sync, non-interactive stdin).
 #
 # @param $@ vendor make targets/overrides (e.g. "apps packages=module_driver")
 #
vendor_make_nosync() {
    ( cd "$BUILD_DIR/build" && make "$@" THREAD_ARG="-j$JOBS" </dev/null )
}
# End-func vendor_make_nosync

##
 # @brief Compute SHA-256 hex digest of a file.
 #
file_sha256() {
    sha256sum "$1" | cut -d' ' -f1
}
# End-func file_sha256

##
 # @brief Resolve the active kernel defconfig file path inside the sandbox.
 #
resolve_kernel_config_file() {
    local cfg="$BUILD_DIR/build/.config.in"
    local kname=""
    if [ -f "$cfg" ]; then
        kname="$(sed -n 's/^APP_kernel_config=//p' "$cfg" | head -1 | tr -d '"')"
    fi
    : "${kname:=$KERNEL_CONFIG}"
    local f="$BUILD_DIR/$(sb_path "$KERNEL_DIR")/arch/mips/configs/$kname"
    [ -f "$f" ] || return 1
    printf '%s' "$f"
}
# End-func resolve_kernel_config_file

##
 # @brief Resolve the active Buildroot defconfig file path inside the sandbox.
 #
resolve_br_config_file() {
    local cfg="$BUILD_DIR/build/.config.in"
    local rel=""
    if [ -f "$cfg" ]; then
        rel="$(sed -n 's/^APP_br_config_file=//p' "$cfg" | head -1 | tr -d '"')"
    fi
    if [ -n "$rel" ] && [ -f "$BUILD_DIR/build/$rel" ]; then
        printf '%s' "$BUILD_DIR/build/$rel"
        return 0
    fi
    if [ -f "$BUILD_DIR/build/configs/buildroot/$ROOTFS_CONFIG" ]; then
        printf '%s' "$BUILD_DIR/build/configs/buildroot/$ROOTFS_CONFIG"
        return 0
    fi
    if [ -f "$BUILD_DIR/buildroot/buildroot/configs/$ROOTFS_CONFIG" ]; then
        printf '%s' "$BUILD_DIR/buildroot/buildroot/configs/$ROOTFS_CONFIG"
        return 0
    fi
    return 1
}
# End-func resolve_br_config_file

##
 # @brief Normalize $KERNEL_DIR/.config non-interactively via Kconfig olddefconfig.
 #
normalize_kernel_dotconfig() {
    local k_dir="$BUILD_DIR/$(sb_path "$KERNEL_DIR")"
    [ -f "$k_dir/.config" ] || die "kernel .config missing ($k_dir/.config)"

    local k_tc_bin="$TOOLCHAINS_DIR/mips-gcc930-glibc228/bin"
    if [ -d "$BUILD_DIR/tools/toolchains/mips-gcc930-glibc228/bin" ]; then
        k_tc_bin="$BUILD_DIR/tools/toolchains/mips-gcc930-glibc228/bin:$k_tc_bin"
    fi
    PATH="$k_tc_bin:$PATH" make -C "$k_dir" ARCH=mips olddefconfig --no-print-directory </dev/null
    rm -f "$k_dir/.config.old"
}
# End-func normalize_kernel_dotconfig

##
 # @brief Normalize buildroot/.config non-interactively via Kconfig olddefconfig.
 #
normalize_buildroot_dotconfig() {
    local br_dir="$BUILD_DIR/buildroot/buildroot"
    [ -f "$br_dir/.config" ] || die "buildroot .config missing ($br_dir/.config)"

    make -C "$br_dir" olddefconfig --no-print-directory </dev/null
    rm -f "$br_dir/.config.old"
}
# End-func normalize_buildroot_dotconfig

##
 # @brief Record current SHA-256 stamps for APP_CONFIG, KERNEL_CONFIG, ROOTFS_CONFIG,
 #        and the normalized kernel/buildroot .config files.
 #
record_defconfig_stamps() {
    local stamps="$BUILD_DIR/.stamps"
    mkdir -p "$stamps"

    local app_f="$BUILD_DIR/build/configs/$APP_CONFIG"
    if [ -f "$app_f" ] && [ -s "$BUILD_DIR/build/.config.in" ]; then
        file_sha256 "$app_f" > "$stamps/app_defconfig.sha256"
    fi

    local k_dir="$BUILD_DIR/$(sb_path "$KERNEL_DIR")"
    local k_f=""
    k_f="$(resolve_kernel_config_file || true)"
    if [ -n "$k_f" ] && [ -f "$k_dir/.config" ]; then
        file_sha256 "$k_f" > "$stamps/kernel_defconfig.sha256"
        file_sha256 "$k_dir/.config" > "$stamps/kernel_dotconfig.sha256"
    fi

    local br_dir="$BUILD_DIR/buildroot/buildroot"
    local br_f=""
    br_f="$(resolve_br_config_file || true)"
    if [ -n "$br_f" ] && [ -f "$br_dir/.config" ]; then
        file_sha256 "$br_f" > "$stamps/buildroot_defconfig.sha256"
        file_sha256 "$br_dir/.config" > "$stamps/buildroot_dotconfig.sha256"
    fi
}
# End-func record_defconfig_stamps

##
 # @brief Compare SHA-256 of APP_CONFIG, KERNEL_CONFIG, ROOTFS_CONFIG, and normalized
 #        .config files against sandbox stamps in $BUILD_DIR/.stamps/, refreshing and
 #        running non-interactive olddefconfig whenever a source defconfig changed or
 #        a prior run was interrupted mid-config.
 #
 # @note Fixes vendor cmd_kernel.mk / cmd_buildroot.mk copying defconfig -> .config
 #       without olddefconfig (which drops into interactive oldconfig on a real TTY),
 #       and recovers cleanly if an earlier build was interrupted (Ctrl+C / Ctrl+Z)
 #       before .config normalization finished.
 #
sync_defconfig_stamp() {
    load_product
    local stamps="$BUILD_DIR/.stamps"
    mkdir -p "$stamps"

    local cfg="$BUILD_DIR/build/.config.in"
    local app_f="$BUILD_DIR/build/configs/$APP_CONFIG"
    local app_stamp="$stamps/app_defconfig.sha256"
    local k_def_stamp="$stamps/kernel_defconfig.sha256"
    local k_dot_stamp="$stamps/kernel_dotconfig.sha256"
    local br_def_stamp="$stamps/buildroot_defconfig.sha256"
    local br_dot_stamp="$stamps/buildroot_dotconfig.sha256"
    local need_app=0

    if [ "${FORCE_CONFIG:-0}" = "1" ]; then
        need_app=1
    elif [ ! -s "$cfg" ] || ! grep -q "^APP_uboot_config=$UBOOT_CONFIG\$" "$cfg"; then
        need_app=1
    elif [ -f "$app_f" ]; then
        local app_sha old_app_sha=""
        app_sha="$(file_sha256 "$app_f")"
        [ -f "$app_stamp" ] && old_app_sha="$(cat "$app_stamp")"
        if [ "$app_sha" != "$old_app_sha" ]; then
            info "app defconfig changed ($APP_CONFIG): refreshing .config.in + config.h"
            need_app=1
        fi
    fi

    if [ "$need_app" = "1" ]; then
        info "applying product configuration: $APP_CONFIG"
        rm -f "$app_stamp" "$k_def_stamp" "$k_dot_stamp" "$br_def_stamp" "$br_dot_stamp"
        vendor_make_nosync "$APP_CONFIG"
        normalize_kernel_dotconfig
        normalize_buildroot_dotconfig
        record_defconfig_stamps
        return 0
    fi

    local refreshed=0

    local k_f="" k_dir="$BUILD_DIR/$(sb_path "$KERNEL_DIR")"
    k_f="$(resolve_kernel_config_file || true)"
    if [ -n "$k_f" ]; then
        local k_sha old_k_sha=""
        k_sha="$(file_sha256 "$k_f")"
        [ -f "$k_def_stamp" ] && old_k_sha="$(cat "$k_def_stamp")"
        if [ ! -f "$k_dir/.config" ] || [ "$k_sha" != "$old_k_sha" ]; then
            info "kernel defconfig changed ($(basename "$k_f")): refreshing & normalizing kernel .config"
            rm -f "$k_def_stamp" "$k_dot_stamp"
            vendor_make_nosync set_kernel_configs
            normalize_kernel_dotconfig
            printf '%s\n' "$k_sha" > "$k_def_stamp"
            file_sha256 "$k_dir/.config" > "$k_dot_stamp"
            refreshed=1
        else
            local k_dot_sha old_k_dot_sha=""
            k_dot_sha="$(file_sha256 "$k_dir/.config")"
            [ -f "$k_dot_stamp" ] && old_k_dot_sha="$(cat "$k_dot_stamp")"
            if [ "$k_dot_sha" != "$old_k_dot_sha" ]; then
                info "kernel .config unverified or modified: normalizing via olddefconfig"
                rm -f "$k_dot_stamp"
                normalize_kernel_dotconfig
                file_sha256 "$k_dir/.config" > "$k_dot_stamp"
                refreshed=1
            fi
        fi
    fi

    local br_f="" br_dir="$BUILD_DIR/buildroot/buildroot"
    br_f="$(resolve_br_config_file || true)"
    if [ -n "$br_f" ]; then
        local br_sha old_br_sha=""
        br_sha="$(file_sha256 "$br_f")"
        [ -f "$br_def_stamp" ] && old_br_sha="$(cat "$br_def_stamp")"
        if [ ! -f "$br_dir/.config" ] || [ "$br_sha" != "$old_br_sha" ]; then
            info "buildroot defconfig changed ($(basename "$br_f")): refreshing & normalizing buildroot .config"
            rm -f "$br_def_stamp" "$br_dot_stamp"
            vendor_make_nosync set_buildroot_configs
            normalize_buildroot_dotconfig
            printf '%s\n' "$br_sha" > "$br_def_stamp"
            file_sha256 "$br_dir/.config" > "$br_dot_stamp"
            refreshed=1
        else
            local br_dot_sha old_br_dot_sha=""
            br_dot_sha="$(file_sha256 "$br_dir/.config")"
            [ -f "$br_dot_stamp" ] && old_br_dot_sha="$(cat "$br_dot_stamp")"
            if [ "$br_dot_sha" != "$old_br_dot_sha" ]; then
                info "buildroot .config unverified or modified: normalizing via olddefconfig"
                rm -f "$br_dot_stamp"
                normalize_buildroot_dotconfig
                file_sha256 "$br_dir/.config" > "$br_dot_stamp"
                refreshed=1
            fi
        fi
    fi

    if [ "$refreshed" = "0" ]; then
        echo "  configuration up to date for product '$PRODUCT'"
    fi
}
# End-func sync_defconfig_stamp

##
 # @brief Run the vendor defconfig for the product (text mode configuration).
 #
do_config() {
    sync_sources
    FORCE_CONFIG=1 sync_defconfig_stamp
    info "configuration written: $BUILD_DIR/build/.config.in + config.h"
}
# End-func do_config

##
 # @brief Apply/refresh the product configuration inside the sandbox if needed.
 #
ensure_config() {
    sync_defconfig_stamp
}
# End-func ensure_config

##
 # @brief Purge $BUILD_DIR/module_driver/output before building module_driver so
 #        disabled packages never linger in output/ or driver_default_init_script.sh.
 #
 # @note Cleaning output/ does NOT trigger .o recompilation: module_driver's
 #       module_srcs runs incremental kbuild in each active source directory,
 #       finalize_hooks re-copy active .ko/.sh into output/, and target_final
 #       regenerates output/driver_default_init_script.sh solely from output/*.sh.
 #
clean_module_driver_output() {
    load_product
    local cfg="$BUILD_DIR/build/.config.in"
    local md_out="$BUILD_DIR/module_driver/output"
    if [ -d "$BUILD_DIR/module_driver" ] && [ -f "$cfg" ] && grep -q '^APP_module_driver=y$' "$cfg"; then
        rm -rf "$md_out"
        mkdir -p "$md_out"
    fi
}
# End-func clean_module_driver_output

##
 # @brief Reconcile $TARGET/module_driver against active module_driver/output/
 #        and active in-tree kernel '=m' modules from modules.order.
 #
 # @note Scoped to x2000_minilite (or STAGE_KERNEL_MODULES=y) so darwin_v211
 #       behavior stays untouched. Guarantees disabled module_driver packages
 #       and migrated/removed in-tree '=m' modules never linger in rootfs even
 #       if .stamps/kernel_staged_modules.txt is missing.
 #
reconcile_target_module_driver() {
    load_product
    if [ "$PRODUCT" != "x2000_minilite" ] && [ "${STAGE_KERNEL_MODULES:-n}" != "y" ]; then
        return 0
    fi

    local target_md="$BUILD_DIR/buildroot/buildroot/output/target/module_driver"
    [ -d "$target_md" ] || return 0

    local md_out="$BUILD_DIR/module_driver/output"
    local k_dir="$BUILD_DIR/$(sb_path "$KERNEL_DIR")"
    local stamps="$BUILD_DIR/.stamps"
    mkdir -p "$stamps"

    local allow_file="$stamps/active_module_driver.txt"
    : > "$allow_file"

    if [ -d "$md_out" ]; then
        find "$md_out" -maxdepth 1 -mindepth 1 -printf '%f\n' >> "$allow_file"
    fi

    if [ -f "$k_dir/.config" ] && grep -q '=m$' "$k_dir/.config" && [ -f "$k_dir/modules.order" ]; then
        local mod_rel
        while IFS= read -r mod_rel || [ -n "$mod_rel" ]; do
            [ -n "$mod_rel" ] || continue
            basename "$mod_rel" >> "$allow_file"
        done < "$k_dir/modules.order"
    fi

    LC_ALL=C sort -u -o "$allow_file" "$allow_file"

    local entry base purged=""
    for entry in "$target_md"/* "$target_md"/.[!.]* "$target_md"/..?*; do
        [ -e "$entry" ] || [ -L "$entry" ] || continue
        base="$(basename "$entry")"
        if ! grep -Fxq -- "$base" "$allow_file"; then
            rm -rf "$entry"
            purged="$purged $base"
        fi
    done

    if [ -n "$purged" ]; then
        info "pruned stale target/module_driver entries:${purged}"
    fi
}
# End-func reconcile_target_module_driver

##
 # @brief Build in-tree '=m' kernel modules (when enabled for x2000_minilite) and
 #        stage active modules from modules.order into target/module_driver/.
 #
 # @note darwin_v211 is intentionally untouched so its rootfs stays identical.
 #       pack_images.sh strips *.ko with --strip-debug during image staging.
 #
 # @param $1 set to 1 (default) to invoke "make ... modules", or 0 to re-stage only
 #
stage_kernel_modules() {
    load_product
    local run_make="${1:-1}"
    if [ "$PRODUCT" != "x2000_minilite" ] && [ "${STAGE_KERNEL_MODULES:-n}" != "y" ]; then
        return 0
    fi

    local k_dir="$BUILD_DIR/$(sb_path "$KERNEL_DIR")"
    local target_dir="$BUILD_DIR/buildroot/buildroot/output/target"
    local target_md="$target_dir/module_driver"
    local stamp_file="$BUILD_DIR/.stamps/kernel_staged_modules.txt"
    mkdir -p "$BUILD_DIR/.stamps"

    [ -f "$k_dir/.config" ] || return 0

    if grep -q '^CONFIG_MD_BUILTIN=y$' "$k_dir/.config" && [ -d "$target_md" ]; then
        local migrated_mod
        for migrated_mod in \
            utils soc_utils rmem_manager soc_rotator \
            soc_fb_layer_mixer soc_fb lcd_sy049wdm01; do
            rm -f "$target_md/${migrated_mod}.ko" "$target_md/${migrated_mod}.sh"
        done
    fi

    if ! grep -q '=m$' "$k_dir/.config"; then
        if [ -f "$stamp_file" ] && [ -d "$target_md" ]; then
            local old_ko
            while IFS= read -r old_ko || [ -n "$old_ko" ]; do
                [ -n "$old_ko" ] && rm -f "$target_md/$old_ko"
            done < "$stamp_file"
            rm -f "$stamp_file"
        fi
        reconcile_target_module_driver
        return 0
    fi

    local tc_bin="$TOOLCHAINS_DIR/mips-gcc930-glibc228/bin"
    local cross="$tc_bin/mips-linux-gnu-"
    [ -x "${cross}gcc" ] || die "toolchain mips-gcc930-glibc228 not extracted (run: ./build.sh toolchain setup)"

    if [ "$run_make" = "1" ] || [ ! -f "$k_dir/modules.order" ]; then
        info "building in-tree kernel '=m' modules (ARCH=mips, jobs=$JOBS)"
        PATH="$tc_bin:$PATH" make -C "$k_dir" ARCH=mips CROSS_COMPILE="$cross" modules -j"$JOBS" --no-print-directory </dev/null
    fi

    [ -d "$target_dir" ] || return 0
    [ -f "$k_dir/modules.order" ] || return 0
    mkdir -p "$target_md"

    local new_stamp="${stamp_file}.new"
    : > "$new_stamp"
    local mod_rel mod_base staged_list=""
    while IFS= read -r mod_rel || [ -n "$mod_rel" ]; do
        [ -n "$mod_rel" ] || continue
        [ -f "$k_dir/$mod_rel" ] || die "expected kernel module missing: $k_dir/$mod_rel"
        mod_base="$(basename "$mod_rel")"
        cp -f "$k_dir/$mod_rel" "$target_md/$mod_base"
        chmod 0644 "$target_md/$mod_base"
        printf '%s\n' "$mod_base" >> "$new_stamp"
        staged_list="$staged_list $mod_base"
    done < "$k_dir/modules.order"

    LC_ALL=C sort -u -o "$new_stamp" "$new_stamp"

    if [ -f "$stamp_file" ]; then
        local stale_ko
        while IFS= read -r stale_ko || [ -n "$stale_ko" ]; do
            [ -n "$stale_ko" ] && rm -f "$target_md/$stale_ko"
        done < <(LC_ALL=C comm -23 "$stamp_file" "$new_stamp")
    fi
    mv -f "$new_stamp" "$stamp_file"

    reconcile_target_module_driver

    [ -n "$staged_list" ] && info "staged in-tree kernel modules -> target/module_driver:${staged_list}"
    return 0
}
# End-func stage_kernel_modules

##
 # @brief Build kernel image + in-tree '=m' modules and stage them if applicable.
 #
do_kernel() {
    do_vendor_make kernel
    stage_kernel_modules 1
}
# End-func do_kernel

##
 # @brief Rebuild all vendor apps (cleaning stale module_driver/output first).
 #
do_apps() {
    sync_sources
    ensure_config
    clean_module_driver_output
    info "make apps (jobs=$JOBS)"
    vendor_make_nosync apps
    stage_kernel_modules 0
}
# End-func do_apps

##
 # @brief Rebuild the kernel driver modules only (the module_driver package).
 #
do_module_driver() {
    sync_sources
    ensure_config
    clean_module_driver_output
    info "make apps packages=module_driver (jobs=$JOBS)"
    vendor_make_nosync apps packages=module_driver
    stage_kernel_modules 0
}
# End-func do_module_driver

##
 # @brief Pass a vendor make target through inside the sandbox.
 #
 # @param $1 vendor make target (uboot, kernel, buildroot, apps, ...)
 #
do_vendor_make() {
    local target="$1"
    sync_sources
    ensure_config
    info "make $target (jobs=$JOBS)"
    vendor_make_nosync "$target"
}
# End-func do_vendor_make

##
 # @brief Pre-build packages that later packages need at compile time.
 #
 # @note The vendor package order in build/product.mk builds third_party/speexdsp
 #       AFTER libmedia, but libmedia's speex AEC devices include <speex/...>
 #       headers that have to be installed into the buildroot staging sysroot
 #       first.
 #
prebuild_staging_deps() {
    local cfg="$BUILD_DIR/build/.config.in"
    [ -f "$cfg" ] || return 0
    if grep -q '^APP_speexdsp=y' "$cfg"; then
        info "pre-building third_party/speexdsp (required by libmedia speex AEC)"
        vendor_make_nosync app_third_party/speexdsp \
            || die "third_party/speexdsp pre-build failed"
    fi
}
# End-func prebuild_staging_deps

##
 # @brief Build and install standalone configs/module_test/ CLIs into target rootfs.
 #
 # @param $@ optional list of tool subdirectory names (defaults to all discovered subdirs)
 #
build_module_test() {
    load_product
    local mt_src="$CONFIGS_DIR/module_test"
    local mt_build="$BUILD_DIR/module_test"
    local sysroot="$BUILD_DIR/buildroot/buildroot/output/staging"
    local target_dir="$BUILD_DIR/buildroot/buildroot/output/target"
    local tc_bin="$TOOLCHAINS_DIR/mips-gcc930-glibc228/bin"

    [ -f "$mt_src/Makefile" ] || return 0
    [ -d "$sysroot" ] || die "buildroot staging dir missing ($sysroot); run ./build.sh -p $PRODUCT buildroot first"
    [ -d "$target_dir" ] || die "buildroot target dir missing ($target_dir); run ./build.sh -p $PRODUCT buildroot first"
    [ -x "$tc_bin/mips-linux-gnu-gcc" ] || die "toolchain mips-gcc930-glibc228 not extracted (run: ./build.sh toolchain setup)"

    info "syncing configs/module_test -> ${mt_build#$REPO_ROOT/}"
    mkdir -p "$mt_build"
    if [ $# -eq 0 ]; then
        local existing_entry entry_name
        for existing_entry in "$mt_build"/*; do
            [ -e "$existing_entry" ] || [ -L "$existing_entry" ] || continue
            entry_name="$(basename "$existing_entry")"
            [ -e "$mt_src/$entry_name" ] || rm -rf "$existing_entry"
        done
        rsync -a "$mt_src/" "$mt_build/"
    else
        cp -f "$mt_src/Makefile" "$mt_build/Makefile"
        local req_tool
        for req_tool in "$@"; do
            [ -d "$mt_src/$req_tool" ] || die "module_test subdir not found: $mt_src/$req_tool"
            mkdir -p "$mt_build/$req_tool"
            rsync -a "$mt_src/$req_tool/" "$mt_build/$req_tool/"
        done
    fi

    # Generate sysroot + MIPS32r5+MSA compiler wrappers so sub-Makefiles that
    # override CFLAGS := ... still retain --sysroot and -march=mips32r5 -mmsa.
    local wrap_dir="$mt_build/.tc_wrap"
    mkdir -p "$wrap_dir"
    cat > "$wrap_dir/mips-linux-gnu-gcc" <<EOF
#!/bin/sh
exec "$tc_bin/mips-linux-gnu-gcc" -EL -march=mips32r5 -mabi=32 -mnan=2008 -mfp64 -mmsa --sysroot="$sysroot" -I"$sysroot/usr/include" "\$@"
EOF
    cat > "$wrap_dir/mips-linux-gnu-g++" <<EOF
#!/bin/sh
exec "$tc_bin/mips-linux-gnu-g++" -EL -march=mips32r5 -mabi=32 -mnan=2008 -mfp64 -mmsa --sysroot="$sysroot" -I"$sysroot/usr/include" "\$@"
EOF
    chmod 0755 "$wrap_dir/mips-linux-gnu-gcc" "$wrap_dir/mips-linux-gnu-g++"

    local cross="$tc_bin/mips-linux-gnu-"
    local cc="$wrap_dir/mips-linux-gnu-gcc"
    local cxx="$wrap_dir/mips-linux-gnu-g++"
    local ar="${cross}ar"
    local strip="${cross}strip"
    local cflags="-EL -march=mips32r5 -mabi=32 -mnan=2008 -mfp64 -mmsa -D_FILE_OFFSET_BITS=64 -O2 -Wall --sysroot=$sysroot -I$sysroot/usr/include"
    local ldflags="--sysroot=$sysroot -L$sysroot/usr/lib -L$sysroot/lib"

    local -a make_extra=()
    if [ $# -gt 0 ]; then
        make_extra+=("SUBDIRS=$*")
        info "building module_test ($*)"
    else
        info "building module_test (auto-discovered subdirs)"
    fi

    env \
        SDK_ROOT="$BUILD_DIR" \
        SYSROOT="$sysroot" \
        CROSS_COMPILE="$cross" \
        HOSTCC="gcc" \
        CC="$cc" \
        CXX="$cxx" \
        AR="$ar" \
        STRIP="$strip" \
        BASE_CFLAGS="$cflags" \
        CFLAGS="$cflags" \
        CXXFLAGS="$cflags" \
        LDFLAGS="$ldflags" \
        DESTDIR="$target_dir" \
        TARGET_DIR="$target_dir" \
        make -C "$mt_build" -j"$JOBS" \
            SDK_ROOT="$BUILD_DIR" \
            SYSROOT="$sysroot" \
            CROSS_COMPILE="$cross" \
            HOSTCC="gcc" \
            CC="$cc" \
            CXX="$cxx" \
            AR="$ar" \
            STRIP="$strip" \
            BASE_CFLAGS="$cflags" \
            DESTDIR="$target_dir" \
            TARGET_DIR="$target_dir" \
            ${make_extra[@]+"${make_extra[@]}"} \
            install </dev/null

    # Build xota host-tools (misc_gen) to produce factory misc.bin (Slot A ready by default;
    # set MISC_DUAL_SLOT_READY=1 only when factory burn flashes both _a and _b slots).
    local want_misc=0
    if [ $# -eq 0 ] || [ ! -f "$BUILD_DIR/build/output/misc.bin" ]; then
        want_misc=1
    else
        local arg_t
        for arg_t in "$@"; do
            [ "$arg_t" = "xota" ] && want_misc=1
        done
    fi
    if [ "$want_misc" = "1" ] && [ -f "$mt_src/xota/Makefile" ] && grep -q '^host-tools:' "$mt_src/xota/Makefile"; then
        mkdir -p "$mt_build/xota"
        rsync -a "$mt_src/xota/" "$mt_build/xota/"
        make -C "$mt_build/xota" HOSTCC="gcc" host-tools </dev/null
        if [ -x "$mt_build/xota/misc_gen" ]; then
            mkdir -p "$BUILD_DIR/build/output"
            local -a misc_flags=()
            if [ "${MISC_DUAL_SLOT_READY:-0}" = "1" ]; then
                misc_flags+=(--dual-slot-ready)
            fi
            "$mt_build/xota/misc_gen" ${misc_flags[@]+"${misc_flags[@]}"} -o "$BUILD_DIR/build/output/misc.bin"
            info "generated factory A/B metadata: build/output/misc.bin (dual_slot_ready=${MISC_DUAL_SLOT_READY:-0})"
        fi
    fi
}
# End-func build_module_test

##
 # @brief Standalone target: sync and compile/install configs/module_test/.
 #
do_module_test() {
    sync_sources
    build_module_test "$@"
}
# End-func do_module_test

##
 # @brief Merge the product filesystem overlay into the buildroot target tree.
 #
 # @note Applied AFTER the vendor rootfs assembly and module_test installation.
 #       Uses layer-by-layer prune-before-rsync across FS_OVERLAY:
 #         1. Pre-scan all layers (0..N-1) to record the latest layer index where
 #            each '!path' negation appears (plus keep_adbd when
 #            BR2_PACKAGE_ANDROID_TOOLS_ADBD=y).
 #         2. For each layer i = 0..N-1: apply layer i's prune.txt entries
 #            (skipping entries negated at layer >= i or kept via keep_adbd),
 #            then rsync layer i into target_dir.
 #       This guarantees earlier layers' files survive unless pruned by a later
 #       layer's prune.txt, while each layer's own prune.txt cleans vendor or
 #       prior-layer paths immediately before that layer's files are copied.
 #
fs_overlay_apply() {
    load_product
    local target_dir="$BUILD_DIR/buildroot/buildroot/output/target"
    [ -d "$target_dir" ] || return 0

    local -a overlays=()
    local ov
    for ov in $FS_OVERLAY; do
        overlays+=("$ov")
    done

    local br_cfg="$BUILD_DIR/buildroot/buildroot/.config"
    local keep_adbd=0
    if [ -f "$br_cfg" ] && grep -q '^BR2_PACKAGE_ANDROID_TOOLS_ADBD=y$' "$br_cfg"; then
        keep_adbd=1
    fi

    # Pass 1: record the latest layer index where each '!path' negation appears
    local -A neg_idx=()
    local i pf raw p
    for (( i = 0; i < ${#overlays[@]}; i++ )); do
        ov="${overlays[$i]}"
        pf="$REPO_ROOT/$ov/prune.txt"
        [ -f "$pf" ] || continue
        while IFS= read -r raw || [ -n "$raw" ]; do
            raw="${raw%%#*}"
            raw="${raw#"${raw%%[![:space:]]*}"}"
            raw="${raw%"${raw##*[![:space:]]}"}"
            [ -n "$raw" ] || continue
            if [ "${raw#!}" != "$raw" ]; then
                p="${raw#!}"
                p="${p#"${p%%[![:space:]]*}"}"
                while [ "${p#/}" != "$p" ]; do p="${p#/}"; done
                while [ "${p%/}" != "$p" ]; do p="${p%/}"; done
                [ -n "$p" ] && [ "$p" != "." ] || continue
                neg_idx["$p"]="$i"
            fi
        done < "$pf"
    done

    # Pass 2: layer-by-layer prune-before-rsync
    local d n
    for (( i = 0; i < ${#overlays[@]}; i++ )); do
        ov="${overlays[$i]}"
        pf="$REPO_ROOT/$ov/prune.txt"
        if [ -f "$pf" ]; then
            info "fs prune list: $ov/prune.txt"
            while IFS= read -r raw || [ -n "$raw" ]; do
                raw="${raw%%#*}"
                raw="${raw#"${raw%%[![:space:]]*}"}"
                raw="${raw%"${raw##*[![:space:]]}"}"
                [ -n "$raw" ] || continue
                [ "${raw#!}" = "$raw" ] || continue
                p="${raw}"
                while [ "${p#/}" != "$p" ]; do p="${p#/}"; done
                while [ "${p%/}" != "$p" ]; do p="${p%/}"; done
                [ -n "$p" ] && [ "$p" != "." ] || continue
                if [ "$keep_adbd" = "1" ] && [ "$p" = "usr/bin/adbd" ]; then
                    echo "  kept $p (BR2_PACKAGE_ANDROID_TOOLS_ADBD=y)"
                    continue
                fi
                if [ -n "${neg_idx[$p]+x}" ] && [ "${neg_idx[$p]}" -ge "$i" ]; then
                    echo "  kept $p (negated by overlay prune.txt)"
                    continue
                fi
                if [ -e "$target_dir/$p" ] || [ -L "$target_dir/$p" ]; then
                    rm -rf "$target_dir/$p"
                    echo "  pruned $p"
                fi
            done < "$pf"
        fi

        d="$REPO_ROOT/$ov"
        if [ -d "$d" ]; then
            n="$(find "$d" -type f ! -name prune.txt ! -name extra-libs.txt | wc -l)"
            info "fs overlay: $ov ($n files)"
            rsync -a --exclude='prune.txt' --exclude='extra-libs.txt' "$d/" "$target_dir/"
        else
            echo "  [warn] overlay dir missing: $d"
        fi
    done
}
# End-func fs_overlay_apply

##
 # @brief Copy runtime libraries that buildroot does not install.
 #
copy_extra_libs() {
    load_product
    local sysroot="$BUILD_DIR/buildroot/buildroot/output/host/mipsel-buildroot-linux-gnu/sysroot"
    [ -d "$sysroot" ] || sysroot="$BUILD_DIR/buildroot/buildroot/output/staging"
    local dst="$BUILD_DIR/buildroot/buildroot/output/target"
    local ov list pat src f n=0

    [ -d "$sysroot" ] || { echo "  [warn] toolchain sysroot missing, skip extra libs"; return 0; }
    [ -d "$dst" ] || return 0

    for ov in $FS_OVERLAY; do
        list="$REPO_ROOT/$ov/extra-libs.txt"
        [ -f "$list" ] || continue
        while IFS= read -r pat || [ -n "$pat" ]; do
            case "$pat" in ''|'#'*) continue ;; esac
            for src in "$sysroot/lib" "$sysroot/usr/lib"; do
                [ -d "$src" ] || continue
                for f in "$src"/$pat; do
                    [ -e "$f" ] || continue
                    if cp -a "$f" "$dst/lib/" 2>/dev/null; then
                        n=$((n + 1))
                    fi
                done
            done
        done < "$list"
    done
    [ "$n" -gt 0 ] && info "extra runtime libraries installed: $n file(s)" || echo "  [info] no extra runtime libraries needed"
}
# End-func copy_extra_libs

##
 # @brief Hash the product's factory root password for /etc/shadow.
 #
root_password_hash() {
    load_product
    [ -n "$ROOT_PASSWORD" ] || return 0

    local salt="$ROOT_PASSWORD_SALT" h=""
    case "$salt" in
        *[!./0-9A-Za-z]*) die "ROOT_PASSWORD_SALT may only use [./0-9A-Za-z]: '$salt'" ;;
    esac
    [ "${#salt}" -le 16 ] || die "ROOT_PASSWORD_SALT is limited to 16 characters: '$salt'"

    if command -v openssl >/dev/null 2>&1; then
        h="$(openssl passwd -6 -salt "$salt" "$ROOT_PASSWORD" 2>/dev/null || true)"
    fi
    if [ -z "$h" ] && command -v python3 >/dev/null 2>&1; then
        h="$(python3 -c 'import crypt, sys; print(crypt.crypt(sys.argv[1], "$6$" + sys.argv[2]))' \
             "$ROOT_PASSWORD" "$salt" 2>/dev/null || true)"
    fi
    [ -n "$h" ] || die "cannot hash ROOT_PASSWORD: install openssl or python3"

    printf '%s' "$h"
}
# End-func root_password_hash

##
 # @brief Resolve optional boot logo source file for the current product.
 #
resolve_logo_src() {
    if [ -n "${LOGO_SRC:-}" ]; then
        case "$LOGO_SRC" in
            /*) [ -f "$LOGO_SRC" ] && { printf '%s' "$LOGO_SRC"; return 0; } ;;
            *)  [ -f "$REPO_ROOT/$LOGO_SRC" ] && { printf '%s' "$REPO_ROOT/$LOGO_SRC"; return 0; } ;;
        esac
    fi
    local cand
    for cand in "$REPO_ROOT/fs_overlay/$PRODUCT/logo.jpg" "$REPO_ROOT/fs_overlay/common/logo.jpg"; do
        if [ -f "$cand" ]; then
            printf '%s' "$cand"
            return 0
        fi
    done
    return 1
}
# End-func resolve_logo_src

##
 # @brief Pack all root/partition filesystem images from the current target tree.
 #
pack_images() {
    load_product
    local br="$BUILD_DIR/buildroot/buildroot"
    local script="$SCRIPTS_DIR/pack_images.sh"
    local fake="$br/output/host/bin/fakeroot"
    local pw_hash=""
    local logo_src=""

    [ -x "$script" ] || die "packing script missing: $script"
    [ -x "$fake" ] || fake="$(command -v fakeroot || true)"
    [ -n "$fake" ] || die "fakeroot not available (needed for correct image ownership)"

    pw_hash="$(root_password_hash)"
    [ -n "$pw_hash" ] && info "factory root password: from products/$PRODUCT.conf (SHA-512, salt=$ROOT_PASSWORD_SALT)"

    logo_src="$(resolve_logo_src || true)"

    info "packing root filesystem images under fakeroot (media=$MEDIA)"
    env \
        BR_DIR="$br" \
        JOBS="$JOBS" \
        MEDIA="$MEDIA" \
        PRODUCT="$PRODUCT" \
        REPO_ROOT="$REPO_ROOT" \
        FS_OVERLAY="$FS_OVERLAY" \
        ROOT_PASSWORD_HASH="$pw_hash" \
        ROOTFS_SIZE="$ROOTFS_SIZE" \
        APP_SIZE="$APP_SIZE" \
        APP_PART_MAX="$APP_PART_MAX" \
        RESOURCE_SIZE="$RESOURCE_SIZE" \
        RESOURCE_PART_MAX="$RESOURCE_PART_MAX" \
        MANUFACTURER_SIZE="$MANUFACTURER_SIZE" \
        LOGO_SRC="$logo_src" \
        LOGO_SIZE="$LOGO_SIZE" \
        "$fake" -- /bin/sh "$script"

    mkdir -p "$BUILD_DIR/build/output"
    if [ "$MEDIA" = "emmc" ]; then
        local stale
        for stale in rootfs.squashfs rootfs.ubifs rootfs.ubi rootfs.ext2; do
            [ -f "$br/output/images/$stale" ] || rm -f "$BUILD_DIR/build/output/$stale"
        done
    fi

    local f copied=""
    for f in rootfs.squashfs rootfs.ubifs rootfs.ubi userdata.ubifs \
             rootfs.ext4 app.ext4 resource.ext4 manufacturer.ext4 refactory.ext4 \
             userdata.vfat userdata.ext4 rootfs.simg app.simg resource.simg \
             logo.img logo.jpg; do
        if [ -f "$br/output/images/$f" ]; then
            cp -f "$br/output/images/$f" "$BUILD_DIR/build/output/"
            copied="$copied $f($(du -h "$BUILD_DIR/build/output/$f" | cut -f1))"
        fi
    done
    info "images refreshed:${copied:- (none)}"
}
# End-func pack_images

##
 # @brief Rebuild the board root filesystem only (kernel '=m' modules + module_test + overlay + images).
 #
do_fs() {
    sync_sources
    ensure_config
    load_product
    local target_dir="$BUILD_DIR/buildroot/buildroot/output/target"
    local sysroot="$BUILD_DIR/buildroot/buildroot/output/staging"
    [ -d "$target_dir" ] || die "buildroot target dir not found ($target_dir); run ./build.sh -p $PRODUCT all first"
    stage_kernel_modules 1
    if [ "$MODULE_TEST" = "y" ] && [ -f "$CONFIGS_DIR/module_test/Makefile" ] && [ -d "$sysroot" ]; then
        build_module_test
    fi
    fs_overlay_apply
    copy_extra_libs
    pack_images
}
# End-func do_fs

##
 # @brief Full build: configure, u-boot, buildroot, kernel, apps, module_test, overlay, pack.
 #
do_all() {
    sync_sources
    load_product
    info "phase 0/4: product configuration"
    FORCE_CONFIG=1 ensure_config
    info "phase 1/4: u-boot & buildroot (host toolchain + staging sysroot)"
    vendor_make_nosync uboot
    vendor_make_nosync buildroot
    info "phase 2/4: staging dependencies & kernel"
    prebuild_staging_deps
    vendor_make_nosync kernel
    info "phase 3/4: vendor apps & final buildroot pass"
    clean_module_driver_output
    vendor_make_nosync apps
    vendor_make_nosync buildroot
    if [ "$MEDIA" = "nand" ] && grep -q '^APP_system_overlay_bootfs=y' "$BUILD_DIR/build/.config.in" 2>/dev/null; then
        vendor_make_nosync overlay_bootfs
    fi
    info "phase 4/4: kernel '=m' modules, module_test, product overlay, image packing"
    stage_kernel_modules 1
    if [ "$MODULE_TEST" = "y" ] && [ -f "$CONFIGS_DIR/module_test/Makefile" ]; then
        build_module_test
    fi
    fs_overlay_apply
    copy_extra_libs
    pack_images
    if [ "$OTA" = "y" ] && grep -q '^APP_ota_updater=y' "$BUILD_DIR/build/.config.in" 2>/dev/null; then
        vendor_make_nosync ota_img
    fi
}
# End-func do_all

##
 # @brief Collect flashable artifacts into build/release/<output_name>/.
 #
do_release() {
    load_product
    local out="$BUILD_DIR/build/output"
    local rel="$REL_DIR"
    [ -d "$out" ] || die "vendor output dir not found ($out); build first (./build.sh -p $PRODUCT all)"
    rm -rf "$rel"
    mkdir -p "$rel"

    local f layout_note
    if [ "$MEDIA" = "emmc" ]; then
        for f in u-boot-with-spl-mbr-gpt.bin u-boot-with-spl.bin \
                 xImage xImage_split uImage \
                 logo.img logo.jpg env.bin misc.bin \
                 rootfs.ext4 app.ext4 resource.ext4 manufacturer.ext4 refactory.ext4 \
                 userdata.vfat userdata.ext4 \
                 rootfs.simg app.simg resource.simg; do
            [ -f "$out/$f" ] && cp -f "$out/$f" "$rel/"
        done
        # Collect u-boot-with-spl.bin from uboot build dir if CP_UBOOT_IMAGE only copied mbr-gpt
        if [ ! -f "$rel/u-boot-with-spl.bin" ] && [ -f "$BUILD_DIR/bootloader/uboot-x2000/u-boot-with-spl.bin" ]; then
            cp -f "$BUILD_DIR/bootloader/uboot-x2000/u-boot-with-spl.bin" "$rel/"
        fi
        # Collect logo.jpg fallback from fs_overlay if neither logo.img nor logo.jpg was in output/
        if [ ! -f "$rel/logo.img" ] && [ ! -f "$rel/logo.jpg" ]; then
            local logo_src=""
            logo_src="$(resolve_logo_src || true)"
            [ -n "$logo_src" ] && cp -f "$logo_src" "$rel/logo.jpg"
        fi
        # Collect partitions.tab if present in product u-boot overlay or sandbox
        local ptab=""
        if [ -d "$CONFIGS_DIR/uboot/$PRODUCT" ]; then
            ptab="$(find "$CONFIGS_DIR/uboot/$PRODUCT" -name 'partitions.tab' -type f | head -1 || true)"
        fi
        if [ -z "$ptab" ] && [ -f "$BUILD_DIR/bootloader/uboot-x2000/board/ingenic/x2000_base/mb_tsin01/partitions.tab" ]; then
            ptab="$BUILD_DIR/bootloader/uboot-x2000/board/ingenic/x2000_base/mb_tsin01/partitions.tab"
        fi
        if [ -n "$ptab" ] && [ -f "$ptab" ]; then
            cp -f "$ptab" "$rel/partitions.tab"
        fi
        # Bundle authoritative Cloner configuration for x2000_minilite if present
        if [ "$PRODUCT" = "x2000_minilite" ] && [ -f "$REPO_ROOT/device/vot_x2000h_minilite.cfg" ]; then
            cp -f "$REPO_ROOT/device/vot_x2000h_minilite.cfg" "$rel/vot_x2000h_minilite.cfg"
        fi
        layout_note="eMMC GPT (see partitions.tab)"
    else
        # NAND (darwin_v211 house layout)
        for f in u-boot-spl-pad.bin u-boot-with-spl.bin xImage xImage_split rootfs.squashfs \
                 rootfs.ubifs rootfs.ubi userdata.ubifs overlay_bootfs.squashfs image.bin; do
            [ -f "$out/$f" ] && cp -f "$out/$f" "$rel/"
        done
        layout_note="see device/NAND_LAYOUT.md"
    fi

    if [ -d "$out/ota" ] && [ "$OTA" = "y" ]; then
        info "copying OTA package"
        rsync -a --delete "$out/ota/" "$rel/ota/"
    fi

    local rel_files
    rel_files="$(cd "$rel" && find . -maxdepth 1 -type f ! -name 'md5sum.txt' ! -name 'notes.txt' ! -name 'NAND_LAYOUT.md' -printf '%f\n' | sort)"
    if [ -n "$rel_files" ]; then
        ( cd "$rel" && printf '%s\n' "$rel_files" | xargs md5sum -- > md5sum.txt )
    else
        : > "$rel/md5sum.txt"
    fi

    {
        echo "product      : $PRODUCT_NAME ($PRODUCT)"
        echo "chip/media   : $CHIP / $MEDIA"
        echo "app defconfig: $APP_CONFIG"
        echo "kernel       : $KERNEL_DIR ($KERNEL_CONFIG)"
        echo "uboot        : $UBOOT_CONFIG"
        echo "buildroot    : $ROOTFS_CONFIG"
        echo "build time   : $(date -Iseconds)"
        echo "git          : $(git -C "$REPO_ROOT" describe --always --dirty 2>/dev/null || echo '-')"
        echo "layout       : $layout_note"
    } > "$rel/notes.txt"

    info "release ready: $rel"
    ls -lh "$rel"
}
# End-func do_release

##
 # @brief Locate a required offline Buildroot archive across tracked/external dl dirs
 #        (supporting both <dir>/<pkg>/<archive> and flat <dir>/<archive>), verify it
 #        is not an unhydrated Git LFS pointer, and optionally check its SHA-256.
 #
 # @param $1 package subdir name (e.g. e2fsprogs)
 # @param $2 archive filename (e.g. e2fsprogs-1.45.5.tar.gz)
 # @param $3 optional expected SHA-256 hex digest
 #
check_offline_dl_archive() {
    local pkg="$1"
    local arch="$2"
    local want_sha="${3:-}"
    local found="" dir cand

    for dir in "${BR2_DL_CACHE:-}" "$REPO_ROOT/dl_cache" "$CONFIGS_DIR/dl_cache" "$VENDOR_DIR/buildroot/buildroot/dl"; do
        [ -n "$dir" ] && [ -d "$dir" ] || continue
        for cand in "$dir/$pkg/$arch" "$dir/$arch"; do
            if [ -f "$cand" ]; then
                found="$cand"
                break 2
            fi
        done
    done

    if [ -z "$found" ]; then
        echo "  [MISS] offline dl archive: $pkg/$arch (missing from configs/dl_cache/ and vendor/buildroot/buildroot/dl/)"
        return 1
    fi

    if head -c 48 "$found" 2>/dev/null | grep -q '^version https://git-lfs\.github\.com/spec/'; then
        echo "  [FAIL] $pkg/$arch is an unhydrated Git LFS pointer (${found#$REPO_ROOT/}) -> run: git lfs pull"
        return 1
    fi

    if [ -n "$want_sha" ]; then
        local got_sha
        got_sha="$(sha256sum "$found" | cut -d' ' -f1)"
        if [ "$got_sha" != "$want_sha" ]; then
            echo "  [FAIL] $pkg/$arch sha256 mismatch (${found#$REPO_ROOT/})"
            echo "         expect $want_sha"
            echo "         actual $got_sha"
            return 1
        fi
    fi

    echo "  [ OK ] offline dl: $pkg/$arch (${found#$REPO_ROOT/})"
    return 0
}
# End-func check_offline_dl_archive

##
 # @brief Self-test: product conf, defconfigs, vendor tree, offline dl, toolchains, host tools.
 #
do_check() {
    local rc=0
    echo "--- product ---"
    if [ -f "$PRODUCTS_DIR/$PRODUCT.conf" ]; then
        load_product
        echo "  [ OK ] $PRODUCT / chip=$CHIP media=$MEDIA"
        echo "         sandbox=$BUILD_DIR  release=$REL_DIR"
        echo "         apps=$APP_CONFIG"
        echo "         kernel=$KERNEL_CONFIG uboot=$UBOOT_CONFIG buildroot=$ROOTFS_CONFIG"

        # Verify all 4 product configuration sources resolve in configs/ or vendor/
        local found_app="" found_k="" found_br="" found_ub=0 p
        for p in "$CONFIGS_DIR/build/$PRODUCT/configs/$APP_CONFIG" \
                 "$CONFIGS_DIR/build/common/configs/$APP_CONFIG" \
                 "$VENDOR_DIR/build/configs/$APP_CONFIG"; do
            [ -f "$p" ] && { found_app="$p"; break; }
        done
        if [ -n "$found_app" ]; then
            echo "  [ OK ] app defconfig: ${found_app#$REPO_ROOT/}"
        else
            echo "  [FAIL] app defconfig not found: $APP_CONFIG"; rc=1
        fi

        local k_rel
        k_rel="$(sb_path "$KERNEL_DIR")"
        for p in "$CONFIGS_DIR/kernel/$PRODUCT/arch/mips/configs/$KERNEL_CONFIG" \
                 "$CONFIGS_DIR/kernel/common/arch/mips/configs/$KERNEL_CONFIG" \
                 "$VENDOR_DIR/$k_rel/arch/mips/configs/$KERNEL_CONFIG"; do
            [ -f "$p" ] && { found_k="$p"; break; }
        done
        if [ -n "$found_k" ]; then
            echo "  [ OK ] kernel defconfig: ${found_k#$REPO_ROOT/}"
        else
            echo "  [FAIL] kernel defconfig not found: $KERNEL_CONFIG"; rc=1
        fi

        for p in "$CONFIGS_DIR/uboot/$PRODUCT/boards.cfg" \
                 "$CONFIGS_DIR/uboot/common/boards.cfg" \
                 "$VENDOR_DIR/bootloader/uboot-x2000/boards.cfg"; do
            if [ -f "$p" ] && awk -v c="$UBOOT_CONFIG" '$0 !~ /^[[:space:]]*#/ && $1 == c {f=1} END{exit !f}' "$p"; then
                echo "  [ OK ] uboot board entry '$UBOOT_CONFIG' in ${p#$REPO_ROOT/}"
                found_ub=1
                break
            fi
        done
        if [ "$found_ub" = "0" ]; then
            echo "  [FAIL] uboot board entry not found in boards.cfg: $UBOOT_CONFIG"; rc=1
        fi

        for p in "$CONFIGS_DIR/build/$PRODUCT/configs/buildroot/$ROOTFS_CONFIG" \
                 "$CONFIGS_DIR/build/common/configs/buildroot/$ROOTFS_CONFIG" \
                 "$VENDOR_DIR/build/configs/buildroot/$ROOTFS_CONFIG" \
                 "$VENDOR_DIR/buildroot/buildroot/configs/$ROOTFS_CONFIG"; do
            [ -f "$p" ] && { found_br="$p"; break; }
        done
        if [ -n "$found_br" ]; then
            echo "  [ OK ] buildroot defconfig: ${found_br#$REPO_ROOT/}"
        else
            echo "  [FAIL] buildroot defconfig not found: $ROOTFS_CONFIG"; rc=1
        fi
    else
        echo "  [FAIL] missing $PRODUCTS_DIR/$PRODUCT.conf"; rc=1
    fi

    echo "--- factory login ---"
    if [ -n "${ROOT_PASSWORD:-}" ]; then
        echo "  [ OK ] account root, password from products/$PRODUCT.conf (salt=$ROOT_PASSWORD_SALT)"
        local pw_hash=""
        pw_hash="$(root_password_hash 2>/dev/null || true)"
        if [ -z "$pw_hash" ]; then
            echo "  [FAIL] cannot hash ROOT_PASSWORD: install openssl or python3"; rc=1
        else
            echo "         hash $pw_hash"
            local shadow="$BUILD_DIR/buildroot/buildroot/output/target/etc/shadow"
            if [ -f "$shadow" ]; then
                if [ "$(awk -F: '$1=="root"{print $2}' "$shadow")" = "$pw_hash" ]; then
                    echo "  [ OK ] sandbox rootfs matches (shadow mode $(stat -c %a "$shadow"))"
                else
                    echo "         [info] sandbox target/etc/shadow untouched (hash is injected during pack_images staging)"
                fi
            else
                echo "         [info] no sandbox target tree yet, nothing to compare"
            fi
        fi
    else
        echo "  [warn] ROOT_PASSWORD not set in products/$PRODUCT.conf: root has no password"
    fi

    echo "--- vendor tree ---"
    local v="$VENDOR_DIR"
    local d
    for d in build bootloader/uboot-x2000 kernel/kernel buildroot/buildroot buildroot/buildroot_patch \
             module_driver wireless/bcm third_party doc/.Markdown; do
        if [ -d "$v/$d" ]; then echo "  [ OK ] vendor/$d"; else echo "  [MISS] vendor/$d"; rc=1; fi
    done
    if [ -n "${WIRELESS_DIR:-}" ]; then
        if [ -d "$REPO_ROOT/$WIRELESS_DIR" ]; then
            echo "  [ OK ] $WIRELESS_DIR (product wireless)"
        else
            echo "  [MISS] $WIRELESS_DIR (product wireless)"; rc=1
        fi
    fi

    echo "--- overlays & offline dl ---"
    local ov
    for ov in ${FS_OVERLAY:-}; do
        if [ -d "$REPO_ROOT/$ov" ]; then
            echo "  [ OK ] $ov"
        else
            echo "  [FAIL] missing fs overlay dir: $ov"; rc=1
        fi
    done
    if [ -f "$CONFIGS_DIR/module_test/Makefile" ]; then
        echo "  [ OK ] configs/module_test/Makefile (MODULE_TEST=${MODULE_TEST:-n})"
    elif [ "${MODULE_TEST:-n}" = "y" ]; then
        echo "  [FAIL] configs/module_test/Makefile missing while MODULE_TEST=y"; rc=1
    else
        echo "  [info] configs/module_test/Makefile not present"
    fi
    if [ -d "$CONFIGS_DIR/dl_cache" ]; then
        echo "  [ OK ] configs/dl_cache/ ($(find "$CONFIGS_DIR/dl_cache" -type f | wc -l) Git-LFS archive(s))"
    else
        echo "  [warn] configs/dl_cache/ directory missing"
    fi
    if [ -d "$REPO_ROOT/dl_cache" ]; then
        echo "  [info] external dl_cache/ override present ($(find "$REPO_ROOT/dl_cache" -type f | wc -l) archive(s))"
    fi
    if [ -n "${BR2_DL_CACHE:-}" ]; then
        if [ -d "$BR2_DL_CACHE" ]; then
            echo "  [info] BR2_DL_CACHE=$BR2_DL_CACHE ($(find "$BR2_DL_CACHE" -type f | wc -l) archive(s))"
        else
            echo "  [FAIL] BR2_DL_CACHE directory not found: $BR2_DL_CACHE"; rc=1
        fi
    fi

    # Verify required offline Buildroot archives (absent from vendor/buildroot/buildroot/dl/)
    if [ -f "$VENDOR_DIR/buildroot/buildroot/dl/e2fsprogs/e2fsprogs-1.45.5.tar.xz" ] || \
       [ -f "$CONFIGS_DIR/dl_cache/e2fsprogs/e2fsprogs-1.45.5.tar.xz" ] || \
       [ -f "${BR2_DL_CACHE:-/nonexistent}/e2fsprogs/e2fsprogs-1.45.5.tar.xz" ] || \
       [ -f "${BR2_DL_CACHE:-/nonexistent}/e2fsprogs-1.45.5.tar.xz" ]; then
        check_offline_dl_archive "e2fsprogs" "e2fsprogs-1.45.5.tar.xz" "" || rc=1
    else
        check_offline_dl_archive "e2fsprogs" "e2fsprogs-1.45.5.tar.gz" "$E2FSPROGS_1455_TGZ_SHA256" || rc=1
    fi
    check_offline_dl_archive "hostapd" "hostapd-2.9.tar.gz" "$HOSTAPD_29_TGZ_SHA256" || rc=1
    check_offline_dl_archive "iw" "iw-5.3.tar.xz" "$IW_53_TXZ_SHA256" || rc=1

    echo "--- toolchains ---"
    local t
    for t in ${TOOLCHAINS:-}; do toolchain_check_one "$t" || rc=1; done

    echo "--- host ---"
    command -v python2 >/dev/null && echo "  [ OK ] python2 $(python2 -V 2>&1 | cut -d' ' -f2)" || echo "  [warn] python2 missing (vendor build may need it)"
    command -v python3 >/dev/null && echo "  [ OK ] python3 $(python3 -V 2>&1 | cut -d' ' -f2)" || echo "  [warn] python3 missing"
    command -v rsync   >/dev/null && echo "  [ OK ] rsync"  || { echo "  [FAIL] rsync"; rc=1; }
    command -v fakeroot >/dev/null && echo "  [ OK ] fakeroot" || echo "  [info] host fakeroot missing (will use buildroot host/bin/fakeroot)"
    if [ "${MEDIA:-nand}" = "emmc" ]; then
        if [ -x /sbin/mkfs.ext4 ] || command -v mkfs.ext4 >/dev/null 2>&1; then
            echo "  [ OK ] host mkfs.ext4 available"
        else
            echo "  [info] host mkfs.ext4 missing (will use buildroot host/sbin/mkfs.ext4)"
        fi
    fi
    command -v git-lfs >/dev/null && echo "  [ OK ] git-lfs" || echo "  [warn] git-lfs missing (LFS files will stay as pointers)"

    echo "--- repository ---"
    if [ -d "$REPO_ROOT/.git" ]; then
        local dirty; dirty="$(git -C "$REPO_ROOT" status --porcelain | wc -l)"
        [ "$dirty" = "0" ] && echo "  [ OK ] git status clean" || echo "  [warn] $dirty changed/untracked entries"
    else
        echo "  [warn] not a git repository yet"
    fi

    echo
    [ "$rc" = 0 ] && echo "check: PASS" || echo "check: FAIL (see above)"
    exit "$rc"
}
# End-func do_check

##
 # @brief Delete the build sandbox.
 #
 # @param $1 "all" removes the entire build/ directory (all products + release/);
 #           otherwise removes only build/<product>/ and build/release/<output_name>/.
 #
do_clean() {
    local what="${1:-}"
    if [ "$what" = "all" ]; then
        if [ -d "$BUILD_ROOT" ]; then
            rm -rf "$BUILD_ROOT"
            info "all build sandboxes deleted: $BUILD_ROOT"
        else
            info "no build directory to delete ($BUILD_ROOT)"
        fi
        info "vendor tree untouched by design (builds happen only in the sandbox)"
        return 0
    fi

    if [ -f "$PRODUCTS_DIR/$PRODUCT.conf" ]; then
        load_product
    else
        BUILD_DIR="$BUILD_ROOT/$PRODUCT"
        REL_DIR="$BUILD_ROOT/release/$PRODUCT"
    fi

    local deleted=0
    if [ -d "$BUILD_DIR" ]; then
        rm -rf "$BUILD_DIR"
        info "build sandbox deleted: $BUILD_DIR"
        deleted=1
    fi
    if [ -d "$REL_DIR" ]; then
        rm -rf "$REL_DIR"
        info "release dir deleted: $REL_DIR"
        deleted=1
    fi
    if [ "$deleted" = "0" ]; then
        info "nothing to delete for product '$PRODUCT'"
    fi
}
# End-func do_clean

# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------
TARGET=""
TARGET_ARGS=()
while [ $# -gt 0 ]; do
    case "$1" in
        -p)
            [ $# -ge 2 ] || die "-p requires a product name"
            PRODUCT="$2"
            shift 2
            ;;
        -j)
            [ $# -ge 2 ] || die "-j requires a job count"
            JOBS="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        -*)
            die "unknown option: $1"
            ;;
        *)
            if [ -z "$TARGET" ]; then
                TARGET="$1"
            else
                TARGET_ARGS+=("$1")
            fi
            shift
            ;;
    esac
done

[ -n "$TARGET" ] || { usage; exit 1; }

BUILD_DIR="$BUILD_ROOT/$PRODUCT"
REL_DIR="$BUILD_ROOT/release/$PRODUCT"

##
 # @brief Serialize mutating build.sh invocations per product via flock so
 #        concurrent uboot/kernel/buildroot/module_test runs never clobber
 #        sync_sources() or .config.in simultaneously.
 #
acquire_product_lock() {
    [ "${X2000_LOCK_HELD:-}" = "$PRODUCT" ] && return 0
    command -v flock >/dev/null 2>&1 || return 0
    mkdir -p "$BUILD_ROOT"
    local lockfile="$BUILD_ROOT/.lock.$PRODUCT"
    exec 9>"$lockfile"
    if ! flock -n 9; then
        info "waiting for active '$PRODUCT' build lock ($lockfile) ..."
        flock 9
    fi
    export X2000_LOCK_HELD="$PRODUCT"
}
# End-func acquire_product_lock

case "$TARGET" in
    env)           do_env ;;
    toolchain)     do_toolchain "${TARGET_ARGS[0]:-list}" ;;
    sync)          acquire_product_lock; info "product: $PRODUCT (override with -p <product>)"; sync_sources ;;
    config)        acquire_product_lock; info "product: $PRODUCT (override with -p <product>)"; do_config ;;
    all)           acquire_product_lock; info "product: $PRODUCT (override with -p <product>)"; do_all ;;
    uboot)         acquire_product_lock; info "product: $PRODUCT (override with -p <product>)"; do_vendor_make uboot ;;
    kernel)        acquire_product_lock; info "product: $PRODUCT (override with -p <product>)"; do_kernel ;;
    buildroot)     acquire_product_lock; info "product: $PRODUCT (override with -p <product>)"; do_vendor_make buildroot ;;
    apps)          acquire_product_lock; info "product: $PRODUCT (override with -p <product>)"; do_apps ;;
    module_driver) acquire_product_lock; info "product: $PRODUCT (override with -p <product>)"; do_module_driver ;;
    module_test)   acquire_product_lock; info "product: $PRODUCT (override with -p <product>)"; do_module_test ${TARGET_ARGS[@]+"${TARGET_ARGS[@]}"} ;;
    fs)            acquire_product_lock; info "product: $PRODUCT (override with -p <product>)"; do_fs ;;
    release)       acquire_product_lock; info "product: $PRODUCT (override with -p <product>)"; do_release ;;
    check)         info "product: $PRODUCT (override with -p <product>)"; do_check ;;
    clean)         acquire_product_lock; do_clean "${TARGET_ARGS[0]:-}" ;;
    *)             die "unknown target: $TARGET (see ./build.sh -h)" ;;
esac
