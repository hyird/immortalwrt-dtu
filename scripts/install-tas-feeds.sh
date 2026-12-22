#!/bin/sh

set -eu

cd "$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"

apply_recipe() {
    patch_file="$PWD/scripts/$1.patch"
    if patch --dry-run --forward --fuzz=0 -p1 -d feeds/packages < "$patch_file" >/dev/null 2>&1; then
        patch --forward --fuzz=0 -p1 -d feeds/packages < "$patch_file"
    elif ! patch --dry-run --force --reverse --fuzz=0 -p1 -d feeds/packages < "$patch_file" >/dev/null 2>&1; then
        echo "Unexpected feed recipe for $1; review before updating" >&2
        exit 1
    fi
}

# Pinned feeds survive updates. Accept pristine, compression-only and current recipes.
if ! patch --dry-run --force --reverse --fuzz=0 -p1 -d feeds/packages < scripts/libwebsockets-client.patch >/dev/null 2>&1; then
    apply_recipe libwebsockets-edgenode
    apply_recipe libwebsockets-client
fi
apply_recipe openssh-size

# 固定的官方稳定分支 4.4.1 解析器已在用户回调前更新 inflater draining 状态。
# 旧 4.5.8 回移修复针对重构后的函数，不应重复应用到发布版。
backport_source="$PWD/scripts/libwebsockets-pmd-final.patch"
backport_target="feeds/packages/libs/libwebsockets/patches/950-edgenode-pmd-final.patch"
lws_version=$(sed -n 's/^PKG_VERSION:=//p' feeds/packages/libs/libwebsockets/Makefile)
if [ "$lws_version" != 4.4.1 ]; then
    echo "Expected the pinned openwrt-25.12 libwebsockets 4.4.1; review parser compatibility before updating" >&2
    exit 1
fi
if [ -e "$backport_target" ]; then
    if ! cmp -s "$backport_source" "$backport_target"; then
        echo "libwebsockets backport differs; review before removing" >&2
        exit 1
    fi
    rm "$backport_target"
fi

# Keep the upstream package and opt in to stricter failover only for DTU policies.
mwan3_dir="$PWD/feeds/packages/net/mwan3"
mwan3_patch="$PWD/scripts/mwan3-dtu-last-resort.patch"
if patch --dry-run --forward --fuzz=0 -p1 -d "$mwan3_dir" < "$mwan3_patch" >/dev/null 2>&1; then
    patch --forward --fuzz=0 -p1 -d "$mwan3_dir" < "$mwan3_patch"
elif ! patch --dry-run --reverse --fuzz=0 -p1 -d "$mwan3_dir" < "$mwan3_patch" >/dev/null 2>&1; then
    echo "mwan3 feed source changed; review DTU last-resort behavior" >&2
    exit 1
fi

# The feeds helper scans the current package tree before installing a feed
# source. Seed every in-tree/feed package referenced by a selected package,
# including LuCI's host-side CSS/Lua minifiers, so the scan can resolve their
# virtual host packages without warnings.
rm -rf package/feeds
mkdir -p package/feeds/packages package/feeds/luci
ln -s ../../../feeds/packages/libs/libev package/feeds/packages/libev
ln -s ../../../feeds/packages/libs/libwebsockets package/feeds/packages/libwebsockets
ln -s ../../../feeds/packages/libs/libuv package/feeds/packages/libuv
ln -s ../../../feeds/packages/lang/lua/luasrcdiet package/feeds/packages/luasrcdiet
ln -s ../../../feeds/luci/modules/luci-base package/feeds/luci/luci-base
ln -s ../../../feeds/luci/libs/rpcd-mod-luci package/feeds/luci/rpcd-mod-luci
ln -s ../../../feeds/packages/net/cgi-io package/feeds/packages/cgi-io
ln -s ../../../feeds/luci/contrib/package/ucode-mod-html package/feeds/luci/ucode-mod-html
ln -s ../../../feeds/luci/contrib/package/csstidy package/feeds/luci/csstidy
ln -s ../../../feeds/luci/contrib/package/lucihttp package/feeds/luci/lucihttp

./scripts/feeds install -p packages -f libev
./scripts/feeds install -p packages -f libwebsockets
./scripts/feeds install -p packages -f openssh-sftp-server
./scripts/feeds install -p packages -f mwan3
./scripts/feeds install -p luci -f luci-light
./scripts/feeds install -p luci -f luci-proto-wireguard
./scripts/feeds install -p luci -f luci-app-mwan3
