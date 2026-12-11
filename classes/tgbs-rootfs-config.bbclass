inherit rootfs-overlay-config

# The image integration supplies these mounts. libtgbs does not require a
# particular BSP or an early-init package to have produced them.
TGBS_ROOTFS_BASE ?= "${ROOTFS_OVERLAY_RUNTIME}/base"
TGBS_ROOTFS_STORE ?= "${ROOTFS_OVERLAY_STORE}"
TGBS_ROOTFS_STORAGE ?= "${ROOTFS_OVERLAY_STORAGE}"
TGBS_ROOTFS_ID_CHECK ?= "${@'1' if d.getVar('TGBS_ROOTFS_STORAGE') == 'persistent' else '0'}"

python __anonymous() {
    rootfs_overlay_validate_path(d, "TGBS_ROOTFS_BASE")
    store = rootfs_overlay_validate_path(d, "TGBS_ROOTFS_STORE")
    for prefix in ("/run", "/dev", "/proc", "/sys"):
        if store == prefix or store.startswith(prefix + "/"):
            bb.fatal("TGBS_ROOTFS_STORE must be outside %s" % prefix)
    if d.getVar("TGBS_ROOTFS_STORAGE") not in ("tmpfs", "persistent"):
        bb.fatal("TGBS_ROOTFS_STORAGE must be tmpfs or persistent")
    if d.getVar("TGBS_ROOTFS_ID_CHECK") not in ("0", "1"):
        bb.fatal("TGBS_ROOTFS_ID_CHECK must be 0 or 1")
    if d.getVar("TGBS_ROOTFS_ID_CHECK") == "1" and d.getVar("ROOTFS_BASE_ID_ENABLED") != "1":
        bb.fatal("TGBS_ROOTFS_ID_CHECK requires ROOTFS_BASE_ID_ENABLED")
}

