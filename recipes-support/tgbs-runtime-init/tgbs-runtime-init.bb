SUMMARY = "Runtime cgroup v2 setup for TGBS"
DESCRIPTION = "Prepares the cgroup v2 hierarchy, the root TGBS server and volatile communication channels. System rootfs overlays are configured independently by the image."

LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://tgbs;beginline=1;endline=4;md5=391b3c3c8ef54feb728dabfc62a76739"

SRC_URI = "file://tgbs"

S = "${WORKDIR}"

inherit update-rc.d

INITSCRIPT_NAME = "tgbs"
INITSCRIPT_PARAMS = "start 04 S . stop 99 0 6 ."

RDEPENDS:${PN} += "busybox"

FILES:${PN} = "${sysconfdir}/init.d/tgbs"

do_install() {
	install -d ${D}${sysconfdir}/init.d
	install -m 0755 ${WORKDIR}/tgbs ${D}${sysconfdir}/init.d/tgbs
}
