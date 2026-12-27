# virtio-kbase

Host-side library (`libvkbase.a`) for the `virtio-gpu-kbase-pci` device in
[qemu-gzvm](https://github.com/AnyLaySys/qemu-gzvm).

It receives command packets from the guest PanVK driver
([mesa-virtio](https://github.com/Alhkxsj/mesa-virtio)) over virtio-gpu
capset commands and a shared-memory ring, forwards validated Mali CSF /
memory operations to host `/dev/mali0`, and hands scanout buffers to
QEMU's AGL display path.

## Related Repositories

- [AnyLaySys/qemu-gzvm](https://github.com/AnyLaySys/qemu-gzvm): QEMU device (`hw/display/virtio-gpu-kbase.c`) that links `libvkbase.a`
- [Alhkxsj/mesa-virtio](https://github.com/Alhkxsj/mesa-virtio): Guest PanVK + Zink drivers talking the `virtio-kbase` protocol
- [AnyLaySys/als](https://github.com/AnyLaySys/als): Android app

## Layout

- `include/`: wire protocol (`vkbase_proto.h`) and host entry points (`vkbase.h`)
- `src/`: context lifecycle, BO/heap allocator, CSF queue & event worker, scanout bridge, `panvk-kbase-powerd` client
- `tests/`: offline protocol and submit unit tests
- `scripts/`: helper scripts for staging guest libraries
- `ROADMAP.md`, `ISSUES.md`: development notes and tracked bugs

## Build

```sh
# Native Linux build + offline unit tests
./build.sh

# Android ARM64 static library (for qemu-gzvm)
ANDROID_NDK_ROOT=/path/to/ndk ./build.sh --android
```

`qemu-gzvm/build.sh` builds this repository automatically when compiling
QEMU; manual builds are only needed when developing or running tests.

## Target Hardware

Tested on MediaTek Dimensity 9400+ (MT6991, Mali-G925 MC12, `mali_kbase`
r49p1 / UAPI 1.30) under Android 15+ GZVM.
