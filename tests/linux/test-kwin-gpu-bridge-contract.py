#!/usr/bin/env python3
"""Validate that the KWin bridge is GPU-only and does not leak its preload."""

from __future__ import annotations

import sys
from pathlib import Path


class ContractError(RuntimeError):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ContractError(message)


def require_all(source: str, needles: tuple[str, ...], filename: str) -> None:
    for needle in needles:
        require(needle in source, f"{filename} is missing {needle!r}")


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {Path(sys.argv[0]).name} LINUX_ROOT", file=sys.stderr)
        return 2

    linux_root = Path(sys.argv[1]).resolve()
    interposer_path = linux_root / "kwin_gpu_interposer.cpp"
    dropin_path = linux_root / "packaging" / "virtualdisplay-kwin-gpu.conf.in"
    login_dropin_path = linux_root / "packaging" / "virtualdisplay-login-kwin-gpu.conf.in"
    project_cmake_path = linux_root.parent / "CMakeLists.txt"
    cmake_path = linux_root.parent / "src" / "driver" / "CMakeLists.txt"

    interposer = interposer_path.read_text(encoding="utf-8")
    dropin = dropin_path.read_text(encoding="utf-8")
    login_dropin = login_dropin_path.read_text(encoding="utf-8")
    project_cmake = project_cmake_path.read_text(encoding="utf-8")
    cmake = cmake_path.read_text(encoding="utf-8")

    require_all(interposer, (
        'extern "C" gbm_device *gbm_create_device',
        'extern "C" void gbm_device_destroy',
        "DRM_BUS_FAUX",
        'std::strcmp(device->businfo.faux->name, "virtualdisplay")',
        "deviceinfo.pci->vendor_id == 0x10de",
        "matches > 1",
        "VIRTUALDISPLAY_KWIN_RENDER_PCI",
        "virtualdisplay_kwin_gpu_interposer_abi",
        "return 7",
        "stop_kwin_preload_inheritance",
        "running_inside_kwin",
        "configure_allocator_routing(dlsym)",
        "native_allocator_runtime_compatible",
        "VIRTUALDISPLAY_KWIN_NATIVE_LIBRARY_NAME",
        "software_allocation = options.software",
        "hooks_enabled.store((legacy_allocator && !native_allocator) || native_supported",
        "_ZN4KWin26GbmGraphicsBufferAllocatorC1EP10gbm_devicem",
        "_ZN4KWin26GbmGraphicsBufferAllocatorC1EPNS_9DrmDeviceE",
        'readlink("/proc/self/exe"',
        '"/usr/bin/kwin_wayland"',
        'lizardbyte::common::unset_env("LD_PRELOAD")',
    ), interposer_path.name)
    require('extern "C" int drmGet' not in interposer,
            "bridge must not rewrite libdrm device identities")
    require("bustype = DRM_BUS_PCI" not in interposer,
            "virtual KMS PCI spoofing returned")
    require_all(interposer, (
        "hooks_enabled.load(std::memory_order_acquire)",
        "drmGetNodeTypeFromFd(fd) == DRM_NODE_RENDER",
        "pci_matches(*opened->businfo.pci, identity)",
        "owned_render_fds.emplace(allocator, allocator_fds {render_fd, kms_fd})",
    ), interposer_path.name)
    require("drmIoctl" not in interposer, "physical-connector DRM ioctl suppression returned")
    require("HEADLESS_HDR" not in interposer, "physical headless-HDR policy returned")

    require_all(dropin, (
        "Environment=LD_PRELOAD=@VIRTUALDISPLAY_KWIN_GPU_LIBRARY_NAME@",
        "Environment=VIRTUALDISPLAY_KWIN_GPU_PRELOAD_ACTIVE=1",
        "Environment=KWIN_DISABLE_UDMABUF_IMPORT=1",
    ), dropin_path.name)
    require("LD_PRELOAD=/" not in dropin and "LIBRARY_PATH@" not in dropin,
            "desktop drop-in preloads by path, which the secure-mode loader ignores")
    require("ExecStart=" not in dropin, "desktop drop-in replaces the vendor KWin wrapper")
    require("PATH=" not in dropin, "desktop drop-in intercepts KWin through PATH")
    require_all(login_dropin, (
        "UnsetEnvironment=LD_AUDIT",
        "Environment=LD_PRELOAD=@VIRTUALDISPLAY_KWIN_GPU_LIBRARY_NAME@",
        "Environment=VIRTUALDISPLAY_KWIN_GPU_PRELOAD_ACTIVE=1",
        "Environment=KWIN_DISABLE_UDMABUF_IMPORT=1",
    ), login_dropin_path.name)
    require("ExecStart=" not in login_dropin, "login drop-in replaces the vendor KWin command")
    require("option(BUILD_VIRTUALDISPLAY_KWIN_GPU_BRIDGE" in project_cmake
            and "if(_libvirtualdisplay_build_kwin_bridge)" in cmake,
            "KWin bridge is not guarded by an explicit build option")
    require("plasma-login-kwin_wayland.service.d" in cmake,
            "KWin bridge is not installed for the Plasma login compositor")
    require("virtualdisplay_kwin_capability" not in cmake,
            "obsolete KWin capability-stripping helper is still built")
    require_all(cmake, (
        'set(VIRTUALDISPLAY_KWIN_GPU_LIBRARY_NAME "libvirtualdisplay-kwin-gpu.so")',
        'set(VIRTUALDISPLAY_KWIN_GPU_LIBRARY_INSTALL_DIR "${CMAKE_INSTALL_FULL_LIBDIR}"',
        "WORLD_READ WORLD_EXECUTE SETUID)",
    ), cmake_path.name)
    require("kwin_preload_launcher" not in cmake,
            "obsolete dynamic-loader launcher is still built")

    for obsolete in (
        linux_root / "kwin_capability.c",
        linux_root / "kwin_hdr_interposer.cpp",
        linux_root / "kwin_preload_launcher.cpp",
        linux_root / "packaging" / "virtualdisplay-kwin-hdr.conf.in",
        linux_root / "packaging" / "virtualdisplay-nvidia-display",
        linux_root / "packaging" / "virtualdisplay-nvidia-display.service.in",
    ):
        require(not obsolete.exists(), f"obsolete physical-display artifact remains: {obsolete.name}")

    print("KWin GPU bridge contract: PASS")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except ContractError as error:
        print(f"KWin GPU bridge contract: FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
