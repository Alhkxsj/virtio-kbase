#!/usr/bin/env bash
set -euo pipefail
host=$(realpath "$(dirname "$0")/..")
mesa=$(realpath "$host/../mesa-virtio")
test "$mesa" != "$(realpath -m "$HOME/github/mesa")"
branch="$(git -C "$mesa" branch --show-current)"
test "$branch" = main || test "$branch" = gzvm-virtio
cmp "$host/include/kbase_proto.h" "$mesa/src/panfrost/lib/kmod/virtio/kbase_proto.h"
cd "$mesa"
build=build-virtio
test ! -L "$build"
if [ ! -f "$build/build.ninja" ]; then
  meson setup "$build" --wrap-mode=nodownload -Dgallium-drivers= -Dvulkan-drivers=panfrost \
    -Dpanfrost-kmds=kbase -Dpanfrost-virtio=true -Dglx=disabled -Degl=disabled \
    -Dopengl=false -Dplatforms= -Dbuild-tests=false -Ddebug=false
fi
dir=src/panfrost/vulkan
so=libvulkan_panfrost.so
icd=panfrost_icd.aarch64.json
ninja -C "$build" -j2 "$dir/$so" "$dir/$icd"
python3 - "$build/$dir/$so" "$build/$dir/$icd" "$host" <<'PY'
import hashlib,json,pathlib,subprocess,sys,shutil
so,icd,host=map(pathlib.Path,sys.argv[1:])
digest=lambda f:hashlib.sha256(f.read_bytes()).hexdigest()
assert 'AArch64' in subprocess.check_output(['readelf','-h',so],text=True)
assert b'kbase_virtio_connect' in so.read_bytes()
tag='panvk-'+digest(so)[:16]
prefix=pathlib.Path('/opt/virtio-kbase')/tag
stage=host/'build'/'guest-stage'
out=stage/prefix.relative_to('/')
out.mkdir(parents=True,exist_ok=True)
if not (out/so.name).exists():
    shutil.copy2(so,out/so.name)
assert digest(so)==digest(out/so.name)
manifest=json.loads(icd.read_text())
manifest['ICD']['library_path']=str(prefix/so.name)
(out/'kbase-guest.json').write_text(json.dumps(manifest,indent=2)+'\n')
print(out)
PY
