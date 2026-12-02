#!/bin/sh
##
 # @file scripts/pack_images.sh
 # @date 2026/11/30
 #
 # @brief Pack root and auxiliary filesystem images from the buildroot target tree.
 #
 # @note This script MUST run inside fakeroot (build.sh calls it that way).
 #       All ownership, user/device table, stripping, password injection, and
 #       partition-splitting operations happen inside a temporary staging copy
 #       of $BR_DIR/output/target so the persistent target tree is never
 #       mutated in place.
 #
 # @note Ownership & permission rules enforced after mkusers/makedevs:
 #         /var/empty       root:root 0755 (openssh aborts otherwise)
 #         /var/run/dbus    dbus:dbus      (dbus socket directory)
 #         /bin/busybox     root:root 4755 (suid for multi-call applets)
 #         /tmp             root:root 1777 (world-writable sticky tmp dir)
 #
 # @note Inputs (environment):
 #         BR_DIR              buildroot directory (contains .config and output/)
 #         JOBS                parallelism for mksquashfs (default: 4)
 #         MEDIA               target media: "emmc" or "nand" (optional; auto-
 #                             detects ext2/4 from .config when unset)
 #         PRODUCT             product name (informational)
 #         REPO_ROOT           repository root (for resolving relative paths)
 #         FS_OVERLAY          space-separated overlay paths (logo fallback)
 #         ROOT_PASSWORD_HASH  crypt(3) SHA-512 hash installed as field 2 of
 #                             the root line in /etc/shadow (mode 0600)
 #         ROOTFS_SIZE         fallback eMMC rootfs.ext4 size (default: 128M)
 #         APP_SIZE            initial eMMC app.ext4 size (default: 32M; S20mount expands to GPT size)
 #         APP_PART_MAX        eMMC app_{a,b} GPT partition cap for auto-grow (default: 256M)
 #         RESOURCE_SIZE       initial eMMC resource.ext4 size (default: 32M; S20mount expands to GPT size)
 #         RESOURCE_PART_MAX   eMMC resource_{a,b} GPT partition cap for auto-grow (default: 256M)
 #         MANUFACTURER_SIZE   eMMC manufacturer.ext4 size (default: 16M)
 #         ALLOW_EXT4_AUTOGROW set to 1 to allow ext4 auto-grow past GPT cap (default: 0, hard error)
 #         LOGO_SRC            optional path to boot logo JPEG
 #         LOGO_SIZE           zero-padded size for logo.img (default: 2M)
 #
set -e
umask 022

# Avoid real chown(2) failing with EINVAL inside Linux user namespaces
export FAKEROOTDONTTRYCHOWN=1

BR="${BR_DIR:?BR_DIR not set}"
JOBS="${JOBS:-4}"
MEDIA="${MEDIA:-}"
PRODUCT="${PRODUCT:-}"
REPO_ROOT="${REPO_ROOT:-}"
FS_OVERLAY="${FS_OVERLAY:-}"
ROOTFS_SIZE="${ROOTFS_SIZE:-128M}"
APP_SIZE="${APP_SIZE:-32M}"
APP_PART_MAX="${APP_PART_MAX:-256M}"
RESOURCE_SIZE="${RESOURCE_SIZE:-32M}"
RESOURCE_PART_MAX="${RESOURCE_PART_MAX:-256M}"
MANUFACTURER_SIZE="${MANUFACTURER_SIZE:-16M}"
LOGO_SRC="${LOGO_SRC:-}"
LOGO_SIZE="${LOGO_SIZE:-2M}"

TARGET="$BR/output/target"
IMAGES="$BR/output/images"
CONFIG="$BR/.config"
HOST="$BR/output/host"
FS_BUILD="$BR/output/build/buildroot-fs"
USERS_TABLE="$FS_BUILD/full_users_table.txt"
DEVICES_TABLE="$FS_BUILD/full_devices_table.txt"

PATH="$HOST/bin:$HOST/sbin:$PATH"
export PATH

log()  { echo "  [pack] $*"; }
warn() { echo "  [pack][warn] $*" >&2; }

[ -d "$TARGET" ] || { echo "ERROR: target dir missing: $TARGET" >&2; exit 1; }
[ -f "$CONFIG" ] || { echo "ERROR: buildroot .config missing: $CONFIG" >&2; exit 1; }
mkdir -p "$IMAGES"

cfg()     { sed -n "s/^$1=//p" "$CONFIG" | head -1; }
cfg_str() { cfg "$1" | sed -e 's/^"//' -e 's/"$//'; }

# Convert a human size string (e.g. 128M, 131072K, 131072 [KiB], 1G) to KiB.
# Prints nothing for empty, 0, auto, or invalid values.
size_to_kb() {
    raw="$(printf '%s' "$1" | tr -d '[:space:]"')"
    case "$raw" in
        ''|auto|AUTO) return 0 ;;
    esac
    unit=""
    num="$raw"
    case "$raw" in
        *[kK]) unit="K"; num="${raw%?}" ;;
        *[mM]) unit="M"; num="${raw%?}" ;;
        *[gG]) unit="G"; num="${raw%?}" ;;
    esac
    case "$num" in
        *[!0-9]*|'') return 0 ;;
    esac
    # Strip leading zeros to prevent octal interpretation in POSIX $((...))
    num="$(printf '%s' "$num" | sed 's/^0*//')"
    [ -n "$num" ] || return 0
    case "$unit" in
        K|'') printf '%s' "$num" ;;
        M)    printf '%s' "$((num * 1024))" ;;
        G)    printf '%s' "$((num * 1024 * 1024))" ;;
    esac
}

# Resolve a safe mkfs.ext4 size argument (always with explicit M/K suffix so
# -b 4096 never misinterprets a bare integer as 4K block count) and ensure it
# fits du -sk "$dir" plus ext4 journal/metadata headroom, auto-growing from a
# compact initial size (e.g. 32M) up to max_cap (e.g. 256M GPT partition cap).
fit_ext4_size_arg() {
    dir="$1"
    requested="$2"
    fallback="$3"
    name="$4"
    max_cap="${5:-}"

    req_kb="$(size_to_kb "$requested")"
    if [ -z "$req_kb" ]; then
        req_kb="$(size_to_kb "$fallback")"
    fi
    if [ -z "$req_kb" ]; then
        req_kb=131072
    fi

    cap_kb="$(size_to_kb "$max_cap")"
    if [ -z "$cap_kb" ] || [ "$cap_kb" -lt "$req_kb" ]; then
        cap_kb="$req_kb"
    fi

    used_kb="$(du -sk "$dir" | awk '{print $1}')"
    [ -n "$used_kb" ] || used_kb=0

    # Account for ext4 metadata + journal (4M journal below 128M, 16M at >=128M)
    # plus ~5% block/inode metadata headroom (allows ~102.8M content in 128M rootfs.ext4).
    if [ "$req_kb" -lt 131072 ]; then
        min_kb=$((used_kb + used_kb / 20 + 6144))
        if [ "$min_kb" -ge 131072 ] || [ $(( (min_kb + 4095) / 4096 * 4096 )) -ge 131072 ]; then
            min_kb=$((used_kb + used_kb / 20 + 20480))
        fi
    else
        min_kb=$((used_kb + used_kb / 20 + 20480))
    fi

    if [ "$req_kb" -lt "$min_kb" ]; then
        final_mb=$(( (min_kb + 4095) / 4096 * 4 ))
        final_kb=$((final_mb * 1024))
        used_mb=$(( (used_kb + 1023) / 1024 ))
        req_mb=$(( (req_kb + 1023) / 1024 ))
        cap_mb=$(( (cap_kb + 1023) / 1024 ))
        if [ "$final_kb" -le "$cap_kb" ]; then
            warn "$name content (~${used_mb}M) exceeds initial size (${req_mb}M); auto-growing to ${final_mb}M (GPT cap ${cap_mb}M)"
            printf '%sM' "$final_mb"
        elif [ "${ALLOW_EXT4_AUTOGROW:-0}" = "1" ]; then
            warn "$name content (~${used_mb}M) exceeds GPT cap (${cap_mb}M); auto-sizing to ${final_mb}M (ALLOW_EXT4_AUTOGROW=1)"
            printf '%sM' "$final_mb"
        else
            echo "ERROR: $name content (~${used_mb}M + ext4 metadata/journal requires >=${final_mb}M) exceeds GPT partition cap (${cap_mb}M)" >&2
            echo "ERROR: prune content, raise the partition size in partitions.tab/defconfig, or set ALLOW_EXT4_AUTOGROW=1 to override" >&2
            exit 1
        fi
    elif [ $((req_kb % 1024)) -eq 0 ]; then
        printf '%sM' "$((req_kb / 1024))"
    else
        printf '%sK' "$req_kb"
    fi
}

find_mkfs_ext4() {
    for c in "$HOST/sbin/mkfs.ext4" "$HOST/bin/mkfs.ext4" /sbin/mkfs.ext4 /usr/sbin/mkfs.ext4; do
        if [ -x "$c" ]; then
            printf '%s' "$c"
            return 0
        fi
    done
    command -v mkfs.ext4 2>/dev/null || true
}

make_ext4() {
    mkfs_bin="$1"
    src_dir="$2"
    img_path="$3"
    label="$4"
    size_arg="$5"

    rm -f "$img_path"
    "$mkfs_bin" -q \
        -d "$src_dir" \
        -b 4096 \
        -r 1 \
        -N 0 \
        -m 1 \
        -L "$label" \
        -O ^64bit,^metadata_csum \
        -E lazy_itable_init=0,lazy_journal_init=0 \
        -F "$img_path" "$size_arg"
    chmod 644 "$img_path"
}

# ---------------------------------------------------------------------------
# 0) Temporary staging copy (NEVER mutate $TARGET in place)
# ---------------------------------------------------------------------------
WORK="$(mktemp -d "$BR/output/pack_stage.XXXXXX")"
STAGE="$WORK/rootfs"
STAGE_PARTS="$WORK/parts"
mkdir -p "$STAGE" "$STAGE_PARTS"

cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT
trap 'cleanup; exit 129' HUP
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM

log "staging target tree into temporary workspace (preserving $TARGET)"
if command -v rsync >/dev/null 2>&1; then
    rsync -aH --exclude='/THIS_IS_NOT_YOUR_ROOT_FILESYSTEM' "$TARGET/" "$STAGE/"
else
    cp -a "$TARGET/." "$STAGE/"
    rm -f "$STAGE/THIS_IS_NOT_YOUR_ROOT_FILESYSTEM"
fi
# Remove any dangling host-path symlink /tmp/tmp left by vendor build rules
rm -rf "$STAGE/tmp/tmp"

# ---------------------------------------------------------------------------
# 1) Strip binaries in $STAGE (Buildroot target-finalize policy)
#    Runs BEFORE ownership/makedevs so GNU strip never drops SUID bits (e.g.
#    /bin/busybox 4755) or leaves non-root ownership on rewritten files.
#      - strip executables (mode +x) and shared objects (-s)
#      - strip kernel modules (*.ko) with --strip-debug only (preserving relocs/symbols)
#      - ld-*.so* and libpthread*.so* keep non-debug symbols (--strip-debug)
# ---------------------------------------------------------------------------
stripcmd=""
prefix="$(cfg_str BR2_TOOLCHAIN_EXTERNAL_PREFIX)"
if [ -n "$prefix" ] && [ -x "$HOST/bin/$prefix-strip" ]; then
    stripcmd="$HOST/bin/$prefix-strip"
else
    for c in "$HOST/bin/mips-linux-gnu-strip" "$HOST/bin"/*-strip; do
        [ -x "$c" ] && { stripcmd="$c"; break; }
    done
fi

if [ "$(cfg BR2_STRIP_strip)" = "y" ] && [ -x "$stripcmd" ] && command -v file >/dev/null 2>&1; then
    log "stripping binaries in staging tree (*.ko and ld/libpthread with --strip-debug)"
    find "$STAGE" -type f \( -perm /111 -o -name '*.so*' -o -name '*.ko' \) -exec sh -c '
        stripcmd="$1"; shift
        for f do
            case "$(file -b "$f" 2>/dev/null)" in
                ELF*)
                    case "$f" in
                        *.ko|*/ld-*.so*|*/libpthread*.so*)
                            "$stripcmd" --strip-debug "$f" 2>/dev/null || true ;;
                        *)
                            "$stripcmd" -s "$f" 2>/dev/null || true ;;
                    esac
                    ;;
            esac
        done
    ' sh "$stripcmd" {} +
else
    log "WARNING: not stripping (strip=${stripcmd:-missing}, BR2_STRIP_strip=$(cfg BR2_STRIP_strip), file=$(command -v file || echo missing))"
fi

# ---------------------------------------------------------------------------
# 2) Ownership, Buildroot users table, makedevs permissions & critical modes
# ---------------------------------------------------------------------------
log "normalising staging ownership to root:root"
chown -h -R 0:0 "$STAGE"

log "stripping group/world-write bits in staging tree"
find "$STAGE" -not -type l -exec chmod go-w {} +

if [ -f "$USERS_TABLE" ] && [ -x "$BR/support/scripts/mkusers" ]; then
    user_cnt="$(grep -c '[^[:space:]]' "$USERS_TABLE" 2>/dev/null || true)"
    user_cnt="${user_cnt:-0}"
    if [ "$user_cnt" -gt 0 ]; then
        log "applying users table ($user_cnt entries: $(awk 'NF && $1 !~ /^#/{print $1}' "$USERS_TABLE" | tr '\n' ' '))"
        mkusers_script="$WORK/mkusers_chown.sh"
        BR2_CONFIG="$CONFIG" "$BR/support/scripts/mkusers" "$USERS_TABLE" "$STAGE" > "$mkusers_script"
        if [ -s "$mkusers_script" ]; then
            /bin/sh -e "$mkusers_script"
        fi
    fi
fi

if [ -f "$DEVICES_TABLE" ] && [ -x "$HOST/bin/makedevs" ]; then
    log "applying devices/permissions table (full_devices_table.txt)"
    "$HOST/bin/makedevs" -d "$DEVICES_TABLE" "$STAGE" > /dev/null
elif [ -f "$DEVICES_TABLE" ]; then
    warn "$DEVICES_TABLE found but $HOST/bin/makedevs is missing"
fi

# Enforce critical daemon ownership & mode bits even if full_devices_table.txt
# was missing or generated by a different target configuration.
#   - openssh refuses to run when /var/empty is not root-owned / 0755
#   - dbus requires /var/run/dbus owned by the dbus account
#   - /bin/busybox requires suid 4755 (chown BEFORE chmod so suid is preserved)
#   - /tmp requires sticky 1777
if [ -d "$STAGE/var/empty" ]; then
    chown -h 0:0 "$STAGE/var/empty"
    chmod 755 "$STAGE/var/empty"
fi

if [ -f "$STAGE/etc/passwd" ]; then
    dbus_uid="$(awk -F: '$1=="dbus"{print $3}' "$STAGE/etc/passwd" 2>/dev/null)"
    dbus_gid="$(awk -F: '$1=="dbus"{print $4}' "$STAGE/etc/passwd" 2>/dev/null)"
    if [ -n "$dbus_uid" ] && [ -d "$STAGE/var/run/dbus" ]; then
        chown -h -R "$dbus_uid:$dbus_gid" "$STAGE/var/run/dbus"
        log "var/run/dbus -> uid $dbus_uid"
    fi
fi

if [ -f "$STAGE/bin/busybox" ]; then
    chown -h 0:0 "$STAGE/bin/busybox"
    chmod 4755 "$STAGE/bin/busybox"
fi

mkdir -p "$STAGE/tmp"
chown -h 0:0 "$STAGE/tmp"
chmod 1777 "$STAGE/tmp"

# ---------------------------------------------------------------------------
# 3) Factory root password: products/<product>.conf -> $STAGE/etc/shadow
# ---------------------------------------------------------------------------
if [ -n "${ROOT_PASSWORD_HASH:-}" ]; then
    SHADOW="$STAGE/etc/shadow"
    if [ -f "$SHADOW" ]; then
        tmp="$WORK/shadow.new"
        awk -F: -v h="$ROOT_PASSWORD_HASH" 'BEGIN { OFS = ":" } $1 == "root" { $2 = h } { print }' \
            "$SHADOW" > "$tmp"
        grep -q '^root:' "$tmp" || printf 'root:%s:::::::\n' "$ROOT_PASSWORD_HASH" >> "$tmp"
        cat "$tmp" > "$SHADOW"      # keep inode (hard links, if any)
        rm -f "$tmp"
        chown -h 0:0 "$SHADOW"
        chmod 600 "$SHADOW"
        log "root password installed (shadow, mode 600)"
    else
        warn "no /etc/shadow in staging tree: root password not installed"
    fi
fi

# ---------------------------------------------------------------------------
# 4) Optional boot logo (logo.jpg + zero-padded raw logo.img)
# ---------------------------------------------------------------------------
logo_file=""
if [ -n "$LOGO_SRC" ]; then
    if [ -f "$LOGO_SRC" ]; then
        logo_file="$LOGO_SRC"
    elif [ -n "$REPO_ROOT" ] && [ -f "$REPO_ROOT/$LOGO_SRC" ]; then
        logo_file="$REPO_ROOT/$LOGO_SRC"
    fi
fi
if [ -z "$logo_file" ] && [ -f "$STAGE/logo.jpg" ]; then
    logo_file="$STAGE/logo.jpg"
fi
if [ -z "$logo_file" ] && [ -n "$REPO_ROOT" ] && [ -n "$FS_OVERLAY" ]; then
    for ov in $FS_OVERLAY; do
        [ -f "$REPO_ROOT/$ov/logo.jpg" ] && logo_file="$REPO_ROOT/$ov/logo.jpg"
    done
fi

if [ -n "$logo_file" ] && [ -f "$logo_file" ]; then
    cp -f "$logo_file" "$IMAGES/logo.jpg"
    chmod 644 "$IMAGES/logo.jpg"

    logo_kb="$(size_to_kb "$LOGO_SIZE")"
    [ -n "$logo_kb" ] || logo_kb=2048
    logo_pad_bytes=$((logo_kb * 1024))
    logo_actual_bytes="$(wc -c < "$logo_file" | tr -d '[:space:]')"

    rm -f "$IMAGES/logo.img"
    cp -f "$logo_file" "$IMAGES/logo.img"
    if [ "$logo_actual_bytes" -gt "$logo_pad_bytes" ]; then
        warn "logo ($logo_actual_bytes B) exceeds LOGO_SIZE ($LOGO_SIZE = $logo_pad_bytes B); keeping unpadded logo.img"
    elif command -v truncate >/dev/null 2>&1; then
        truncate -s "$logo_pad_bytes" "$IMAGES/logo.img"
    else
        dd if=/dev/zero of="$IMAGES/logo.img" bs=1 count=0 seek="$logo_pad_bytes" 2>/dev/null
    fi
    chmod 644 "$IMAGES/logo.img"
    log "logo.jpg + logo.img (${logo_actual_bytes}B -> ${LOGO_SIZE})"
fi

# Strip raw boot-partition logo.jpg from staging rootfs BEFORE packing any
# NAND (squashfs/ubifs) or eMMC (ext4) filesystem image.
rm -f "$STAGE/logo.jpg"

# ---------------------------------------------------------------------------
# 5) Media-aware image generation
# ---------------------------------------------------------------------------
want_ext4=0
if [ "$MEDIA" = "emmc" ] \
    || [ "$(cfg BR2_TARGET_ROOTFS_EXT2_4)" = "y" ] \
    || [ "$(cfg BR2_TARGET_ROOTFS_EXT2)" = "y" ]; then
    want_ext4=1
fi

# 5a) rootfs.squashfs (NAND / non-eMMC only; Trap 7 prohibits squashfs on eMMC)
if [ "$MEDIA" != "emmc" ] && [ "$(cfg BR2_TARGET_ROOTFS_SQUASHFS)" = "y" ] && [ -x "$HOST/bin/mksquashfs" ]; then
    comp="gzip"
    [ "$(cfg BR2_TARGET_ROOTFS_SQUASHFS4_LZ4)" = "y" ]  && comp="lz4"
    [ "$(cfg BR2_TARGET_ROOTFS_SQUASHFS4_LZO)" = "y" ]  && comp="lzo"
    [ "$(cfg BR2_TARGET_ROOTFS_SQUASHFS4_LZMA)" = "y" ] && comp="lzma"
    [ "$(cfg BR2_TARGET_ROOTFS_SQUASHFS4_XZ)" = "y" ]   && comp="xz"
    [ "$(cfg BR2_TARGET_ROOTFS_SQUASHFS4_ZSTD)" = "y" ] && comp="zstd"
    log "rootfs.squashfs (-comp $comp)"
    rm -f "$IMAGES/rootfs.squashfs"
    "$HOST/bin/mksquashfs" "$STAGE" "$IMAGES/rootfs.squashfs" \
        -noappend -processors "$JOBS" -comp "$comp" > /dev/null
else
    # Trap 7 compliance: ensure no stale read-only squashfs leaks into output/
    if [ -e "$IMAGES/rootfs.squashfs" ]; then
        log "removing stale rootfs.squashfs"
        rm -f "$IMAGES/rootfs.squashfs"
    fi
fi

# 5b) rootfs.ubifs + rootfs.ubi (NAND writable root filesystem)
if [ "$MEDIA" != "emmc" ] && [ "$(cfg BR2_TARGET_ROOTFS_UBIFS)" = "y" ] && [ -x "$HOST/sbin/mkfs.ubifs" ]; then
    leb="$(cfg BR2_TARGET_ROOTFS_UBIFS_LEBSIZE)"
    minio="$(cfg BR2_TARGET_ROOTFS_UBIFS_MINIOSIZE)"
    maxleb="$(cfg BR2_TARGET_ROOTFS_UBIFS_MAXLEBCNT)"
    ucomp="zlib"
    [ "$(cfg BR2_TARGET_ROOTFS_UBIFS_RT_LZO)" = "y" ] && ucomp="lzo"
    log "rootfs.ubifs (leb=$leb minio=$minio maxleb=$maxleb comp=$ucomp)"
    rm -f "$IMAGES/rootfs.ubifs"
    "$HOST/sbin/mkfs.ubifs" -d "$STAGE" -e "$leb" -c "$maxleb" -m "$minio" \
        -x "$ucomp" -o "$IMAGES/rootfs.ubifs" > /dev/null

    if [ "$(cfg BR2_TARGET_ROOTFS_UBI)" = "y" ] && [ -x "$HOST/sbin/ubinize" ]; then
        peb="$(cfg BR2_TARGET_ROOTFS_UBI_PEBSIZE)"
        ucfg="$WORK/ubinize.cfg"
        {
            echo "[ubifs]"
            echo "mode=ubi"
            echo "vol_id=0"
            echo "vol_type=dynamic"
            echo "vol_name=rootfs"
            echo "vol_alignment=1"
            echo "vol_flags=autoresize"
            echo "image=$IMAGES/rootfs.ubifs"
        } > "$ucfg"
        log "rootfs.ubi (peb=$peb)"
        rm -f "$IMAGES/rootfs.ubi"
        "$HOST/sbin/ubinize" -o "$IMAGES/rootfs.ubi" -m "$minio" -p "$peb" "$ucfg" > /dev/null
        rm -f "$ucfg"
    fi
elif [ "$MEDIA" = "emmc" ]; then
    rm -f "$IMAGES/rootfs.ubifs" "$IMAGES/rootfs.ubi"
fi

# 5c) eMMC ext4 images (rootfs.ext4 + app.ext4 + resource.ext4 + manufacturer.ext4)
if [ "$want_ext4" = "1" ]; then
    mkfs_ext4="$(find_mkfs_ext4)"
    [ -x "$mkfs_ext4" ] || { echo "ERROR: mkfs.ext4 not found in $HOST/sbin or system PATH" >&2; exit 1; }

    # Remove stale Buildroot rootfs.ext2 (buildroot's ext2.mk symlinks rootfs.ext4 -> rootfs.ext2)
    # and strip raw boot-partition logo.jpg from / after step 4 exported logo.img/logo.jpg.
    rm -f "$IMAGES/rootfs.ext2" "$STAGE/logo.jpg"

    # Separate /app, /resource, /manufacturer subtrees into standalone partition
    # staging directories while leaving clean empty mountpoints inside $STAGE.
    mkdir -p "$STAGE_PARTS/app" "$STAGE_PARTS/resource" "$STAGE_PARTS/manufacturer" "$STAGE_PARTS/refactory"
    for part in app resource manufacturer; do
        if [ -d "$STAGE/$part" ] && [ ! -L "$STAGE/$part" ]; then
            rm -rf "$STAGE_PARTS/$part"
            mv "$STAGE/$part" "$STAGE_PARTS/$part"
        fi
        chown -h 0:0 "$STAGE_PARTS/$part"
        chmod 0755 "$STAGE_PARTS/$part"
    done

    for mp in app resource manufacturer refactory userdata; do
        mkdir -p "$STAGE/$mp"
        chown -h 0:0 "$STAGE/$mp"
        chmod 0755 "$STAGE/$mp"
    done

    br_ext2_size="$(cfg_str BR2_TARGET_ROOTFS_EXT2_SIZE)"
    br_ext2_label="$(cfg_str BR2_TARGET_ROOTFS_EXT2_LABEL)"
    [ -n "$br_ext2_label" ] || br_ext2_label="rootfs"

    rootfs_size_arg="$(fit_ext4_size_arg "$STAGE" "$br_ext2_size" "$ROOTFS_SIZE" "rootfs.ext4")"
    app_size_arg="$(fit_ext4_size_arg "$STAGE_PARTS/app" "$APP_SIZE" "32M" "app.ext4" "$APP_PART_MAX")"
    res_size_arg="$(fit_ext4_size_arg "$STAGE_PARTS/resource" "$RESOURCE_SIZE" "32M" "resource.ext4" "$RESOURCE_PART_MAX")"
    mfr_size_arg="$(fit_ext4_size_arg "$STAGE_PARTS/manufacturer" "$MANUFACTURER_SIZE" "16M" "manufacturer.ext4")"

    log "rootfs.ext4 (size=$rootfs_size_arg label=$br_ext2_label tool=$mkfs_ext4)"
    make_ext4 "$mkfs_ext4" "$STAGE" "$IMAGES/rootfs.ext4" "$br_ext2_label" "$rootfs_size_arg"

    log "app.ext4 (size=$app_size_arg label=app)"
    make_ext4 "$mkfs_ext4" "$STAGE_PARTS/app" "$IMAGES/app.ext4" "app" "$app_size_arg"

    log "resource.ext4 (size=$res_size_arg label=resource)"
    make_ext4 "$mkfs_ext4" "$STAGE_PARTS/resource" "$IMAGES/resource.ext4" "resource" "$res_size_arg"

    log "manufacturer.ext4 (size=$mfr_size_arg label=manufacturer)"
    make_ext4 "$mkfs_ext4" "$STAGE_PARTS/manufacturer" "$IMAGES/manufacturer.ext4" "manufacturer" "$mfr_size_arg"
fi

log "done: $(ls -1 "$IMAGES" | tr '\n' ' ')"
