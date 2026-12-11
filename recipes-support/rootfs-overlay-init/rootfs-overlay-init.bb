SUMMARY = "Early init for a read-only base with a writable rootfs overlay"
DESCRIPTION = "Prepares tmpfs or persistent system uppers, retains the immutable base for other consumers, and starts the real init. Independent of TGBS and any BSP."
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

inherit rootfs-overlay-config

SRC_URI = "file://rootfs-overlay-init.in"
S = "${WORKDIR}"
PACKAGE_ARCH = "${MACHINE_ARCH}"
RDEPENDS:${PN} = "busybox"

do_install() {
    install -d ${D}${base_sbindir}
    install -d -m 0700 ${D}${ROOTFS_OVERLAY_STORE}
    sed \
        -e 's|@STORE@|${ROOTFS_OVERLAY_STORE}|g' \
        -e 's|@RUNTIME@|${ROOTFS_OVERLAY_RUNTIME}|g' \
        -e 's|@STORAGE@|${ROOTFS_OVERLAY_STORAGE}|g' \
        -e 's|@DEVICE@|${ROOTFS_OVERLAY_DEVICE}|g' \
        -e 's|@FSTYPE@|${ROOTFS_OVERLAY_FSTYPE}|g' \
        -e 's|@SIZE@|${ROOTFS_OVERLAY_SIZE}|g' \
        -e 's|@ID_CHECK@|${ROOTFS_OVERLAY_ID_CHECK}|g' \
        -e 's|@ID_FILE@|${ROOTFS_BASE_ID_FILE}|g' \
        -e 's|@INIT@|${ROOTFS_OVERLAY_NEXT_INIT}|g' \
        ${S}/rootfs-overlay-init.in > ${D}${base_sbindir}/rootfs-overlay-init
    chmod 0755 ${D}${base_sbindir}/rootfs-overlay-init
}

FILES:${PN} = "${base_sbindir}/rootfs-overlay-init ${ROOTFS_OVERLAY_STORE}"
