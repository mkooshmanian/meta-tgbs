# Shared recipe configuration, selected by the distro or local.conf.
# This file is also usable without TGBS.
ROOTFS_OVERLAY_STORAGE ?= "tmpfs"
ROOTFS_OVERLAY_STORE ?= "/var/lib/overlay"
ROOTFS_OVERLAY_RUNTIME ?= "/run/system/rootfs"
ROOTFS_OVERLAY_DEVICE ?= "LABEL=overlay-state"
ROOTFS_OVERLAY_FSTYPE ?= "ext4"
ROOTFS_OVERLAY_SIZE ?= ""
ROOTFS_OVERLAY_NEXT_INIT ?= "/sbin/init"

ROOTFS_BASE_ID_FILE ?= "/etc/rootfs-base-id"
ROOTFS_OVERLAY_ID_CHECK ?= "${@'1' if d.getVar('ROOTFS_OVERLAY_STORAGE') == 'persistent' else '0'}"
ROOTFS_BASE_ID_ENABLED ?= "${ROOTFS_OVERLAY_ID_CHECK}"

def rootfs_overlay_validate_path(d, name):
    import re
    value = d.getVar(name)
    if not value or not re.fullmatch(r"(?:/[a-zA-Z0-9_.-]+)+", value):
        bb.fatal("%s must be an absolute path without shell metacharacters" % name)
    if any(part in (".", "..") for part in value.split("/")):
        bb.fatal("%s must not contain relative components" % name)
    return value

python __anonymous() {
    import re
    storage = d.getVar("ROOTFS_OVERLAY_STORAGE")
    if storage not in ("tmpfs", "persistent"):
        bb.fatal("ROOTFS_OVERLAY_STORAGE must be tmpfs or persistent")

    store = rootfs_overlay_validate_path(d, "ROOTFS_OVERLAY_STORE")
    runtime = rootfs_overlay_validate_path(d, "ROOTFS_OVERLAY_RUNTIME")
    rootfs_overlay_validate_path(d, "ROOTFS_BASE_ID_FILE")
    rootfs_overlay_validate_path(d, "ROOTFS_OVERLAY_NEXT_INIT")

    for prefix in ("/run", "/dev", "/proc", "/sys"):
        if store == prefix or store.startswith(prefix + "/"):
            bb.fatal("ROOTFS_OVERLAY_STORE must be outside %s" % prefix)
    if not runtime.startswith("/run/"):
        bb.fatal("ROOTFS_OVERLAY_RUNTIME must be below /run")

    for name in ("ROOTFS_OVERLAY_ID_CHECK", "ROOTFS_BASE_ID_ENABLED"):
        if d.getVar(name) not in ("0", "1"):
            bb.fatal("%s must be 0 or 1" % name)
    if d.getVar("ROOTFS_OVERLAY_ID_CHECK") == "1" and d.getVar("ROOTFS_BASE_ID_ENABLED") != "1":
        bb.fatal("ROOTFS_OVERLAY_ID_CHECK requires ROOTFS_BASE_ID_ENABLED")

    size = d.getVar("ROOTFS_OVERLAY_SIZE")
    if size not in ("", "0"):
        if not re.fullmatch(r"[1-9][0-9]*[kKmMgG%]?", size):
            bb.fatal("Invalid ROOTFS_OVERLAY_SIZE")
        if size.endswith("%") and int(size[:-1]) > 100:
            bb.fatal("ROOTFS_OVERLAY_SIZE must not exceed 100%")

    device = d.getVar("ROOTFS_OVERLAY_DEVICE")
    if not device or not re.fullmatch(r"[a-zA-Z0-9_/=:.+-]+", device):
        bb.fatal("Invalid ROOTFS_OVERLAY_DEVICE")
    if not re.fullmatch(r"[a-zA-Z0-9_-]+", d.getVar("ROOTFS_OVERLAY_FSTYPE") or ""):
        bb.fatal("Invalid ROOTFS_OVERLAY_FSTYPE")
}
