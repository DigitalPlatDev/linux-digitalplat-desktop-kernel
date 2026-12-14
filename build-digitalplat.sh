#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# DigitalPlat Linux 7.3.8, December 2026. This tree includes the framebuffer
# console, initial framebuffer mode negotiation and embedded configuration.
# Usage on Linux: bash build-digitalplat.sh UNKERNEL_CHECKOUT SDK_WASM OUTPUT_DIR
# Use https://github.com/pithings/unkernel at the revision below. Follow its
# setup instructions for LLVM 22, Zig 0.16, Binaryen 133 and Node.js 24.
set -euo pipefail
src=$(cd "$(dirname "$0")" && pwd)
sdk=$(realpath "${1:?Provide the unkernel checkout}")
sdk_bundle=$(realpath "${2:?Provide the stock SDK unkernel.wasm}")
out=$(realpath -m "${3:?Provide an output directory outside this source tree}")
test -f "$src/arch/wasm/configs/kw_defconfig"
test "$(git -C "$sdk" rev-parse HEAD)" = 8c60aa603a3e57e385b2abc7217702faf9a6cf81
printf '%s  %s\n' 462be42ae29e3b0797dbb49fd55bf1a092d8b7f31c4dcd781c42038edd52d61b "$sdk_bundle" | sha256sum -c
cmp "$sdk/include/kw_emu.h" "$src/arch/wasm/include/asm/kw_emu.h"
cd "$sdk"
export JOBS="${JOBS:-4}" LOCALVERSION=-digitalplat
export KBUILD_BUILD_USER=digitalplat KBUILD_BUILD_HOST=digitalplat
export KBUILD_BUILD_VERSION="${KBUILD_BUILD_VERSION:-1}"
export KBUILD_BUILD_TIMESTAMP="${KBUILD_BUILD_TIMESTAMP:-$(LC_ALL=C date -u)}"
export BINARYEN_CORES="${BINARYEN_CORES:-2}"
if [[ ! -x vendor/toolchain/bin/wasm-ld ]]; then
    kernel/build.sh toolchain
fi
opt=${WASM_OPT:-wasm-opt}
"$opt" --version
mkdir -p "$out"
for mode in single smp; do
    dest="$out/$mode"
    config=(kw_defconfig)
    zig_options=(-Dkwemu-jit=true)
    if [[ "$mode" = smp ]]; then
        config+=(kw_smp.config)
        zig_options+=(-Dkwemu-atomics=true)
    fi
    zig build -j"$JOBS" "${zig_options[@]}" --prefix "$out/emu-$mode"
    build=(make -C "$src" O="$dest" ARCH=wasm LLVM="$sdk/kernel/tools/fake-llvm/"
        REAL_LLVM="$sdk/vendor/toolchain/bin/" CROSS_COMPILE=wasm64-unknown-unknown-
        HOSTCC=gcc KWEMU="$out/emu-$mode/lib/libkwemu.a")
    "${build[@]}" "${config[@]}"
    "${build[@]}" -j"$JOBS" vmlinux
    "$opt" "$dest/vmlinux" -g --memory64-lowering --table64-lowering -O2 -o "$dest/vmlinux32.wasm"
done
output="$out/terminal.wasm"
up="$out/single"
smp="$out/smp"
stock=$(mktemp -d)
trap 'rm -rf "$stock"' EXIT
node --input-type=module - "$sdk_bundle" "$stock" <<'NODE'
import { readFile, writeFile } from "node:fs/promises";
import { join } from "node:path";

const [bundle, out] = process.argv.slice(2);
const compiled = await WebAssembly.compile(await readFile(bundle));
for (const [section, file] of [["initrd", "base.cpio"], ["datadisk", "kwdata.kwsparse.gz"]]) {
  const [part] = WebAssembly.Module.customSections(compiled, `unkernel.${section}`);
  if (!part?.byteLength) throw new Error(`The official bundle is missing ${section}.`);
  await writeFile(join(out, file), new Uint8Array(part));
}
NODE
mkdir -p "$(dirname "$output")"
bundle=$(realpath kernel/tools/bundle.mjs)
up=${KOUT:-${KW_BUILD:-vendor/build}/kernel}
smp=${KOUT_SMP:-${KW_BUILD:-vendor/build}/kernel-smp}
boot_options=(--datadisk "$stock/kwdata.kwsparse.gz" --cmdline 'console=tty0 console=hvc0 rdinit=/init fbcon=nodefer consoleblank=0' --no-gzip)
node "$bundle" "$up/vmlinux32.wasm" "$stock/base.cpio" --smp "$smp/vmlinux32.wasm" "${boot_options[@]}" -o "$output"
node "$bundle" "$up/vmlinux" "$stock/base.cpio" --smp "$smp/vmlinux" "${boot_options[@]}" -o "${output%.wasm}-memory64.wasm"
