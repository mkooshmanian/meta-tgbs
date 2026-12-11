SUMMARY = "Daemonless TGBS container and channel management library"
DESCRIPTION = "Native C API for container lifecycle, TGBS resource control, observation and immutable channel administration."
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

inherit tgbs-rootfs-config

SRC_URI = " \
    file://domain.h;subdir=sources file://channel.h;subdir=sources file://internal.h;subdir=sources \
    file://rootfs-config.h.in;subdir=sources \
    file://cgroup.c;subdir=sources file://control.c;subdir=sources file://observe.c;subdir=sources \
    file://run.c;subdir=sources file://exec.c;subdir=sources file://rootfs.c;subdir=sources file://bind.c;subdir=sources file://channel.c;subdir=sources \
    file://cpu-runtime.c;subdir=sources file://cpu-runtime.h;subdir=sources \
    file://domain-contract.c;subdir=sources file://domain-contract.h;subdir=sources \
    file://domain-control.c;subdir=sources file://domain-control.h;subdir=sources \
    file://channel-contract.c;subdir=sources file://channel-contract.h;subdir=sources \
    file://queuing-format.h;subdir=sources file://sampling-format.h;subdir=sources \
    file://exports.map;subdir=sources file://tgbs.pc;subdir=sources \
"
# Keep unpacked/generated sources outside the fakeroot-tracked WORKDIR root.
S = "${WORKDIR}/sources"

CFLAGS:append = " -Wall -Wextra"
DEBIAN_NOAUTONAME:${PN} = "1"
RDEPENDS:${PN} += "tgbs-runtime-init"

python do_configure() {
    import os
    source = os.path.join(d.getVar("S"), "rootfs-config.h.in")
    with open(source) as stream:
        text = stream.read()
    values = {
        "BASE": d.getVar("TGBS_ROOTFS_BASE"),
        "STORE": d.getVar("TGBS_ROOTFS_STORE"),
        "PERSISTENT": "1" if d.getVar("TGBS_ROOTFS_STORAGE") == "persistent" else "0",
        "ID_CHECK": d.getVar("TGBS_ROOTFS_ID_CHECK"),
        "ID_FILE": d.getVar("ROOTFS_BASE_ID_FILE").lstrip("/"),
    }
    for name, value in values.items():
        text = text.replace("@%s@" % name, value)
    with open(os.path.join(d.getVar("S"), "rootfs-config.h"), "w") as stream:
        stream.write(text)
}

do_compile() {
    ${CC} ${CFLAGS} -fPIC -shared ${LDFLAGS} \
        -Wl,-soname,libtgbs.so.0 -Wl,--version-script=exports.map \
        -o libtgbs.so.0.1.0 \
        cgroup.c control.c observe.c run.c exec.c rootfs.c bind.c \
        channel.c cpu-runtime.c domain-contract.c domain-control.c channel-contract.c
}

do_install() {
    install -d ${D}${libdir} ${D}${includedir}/tgbs ${D}${libdir}/pkgconfig
    install -m 0755 libtgbs.so.0.1.0 ${D}${libdir}
    ln -sf libtgbs.so.0.1.0 ${D}${libdir}/libtgbs.so.0
    ln -sf libtgbs.so.0 ${D}${libdir}/libtgbs.so
    install -m 0644 domain.h channel.h ${D}${includedir}/tgbs/
    sed -e 's|^prefix=.*|prefix=${prefix}|' \
        -e 's|^libdir=.*|libdir=${libdir}|' \
        -e 's|^includedir=.*|includedir=${includedir}|' \
        tgbs.pc > ${D}${libdir}/pkgconfig/tgbs.pc
}

FILES:${PN} = "${libdir}/libtgbs.so.0*"
FILES:${PN}-dev += " \
    ${includedir}/tgbs/domain.h \
    ${includedir}/tgbs/channel.h \
    ${libdir}/libtgbs.so \
    ${libdir}/pkgconfig/tgbs.pc \
"
