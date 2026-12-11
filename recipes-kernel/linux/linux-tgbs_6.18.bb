SUMMARY = "Linux 6.18 kernel with TGBS"
DESCRIPTION = "Vanilla Linux 6.18 kernel patched with Task Group Bandwidth Server (TGBS)."
HOMEPAGE = "https://github.com/mkooshmanian/TGBS"

LICENSE = "GPL-2.0-only"
LIC_FILES_CHKSUM = "file://COPYING;md5=6bc538ed5bd9a7fc9398086aedcd7e46"

inherit kernel

LINUX_VERSION = "6.18"
TGBS_VERSION = "1.7"

PV = "${LINUX_VERSION}+tgbs${TGBS_VERSION}"

SRC_URI = " \
    https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${LINUX_VERSION}.tar.xz;name=kernel \
    https://github.com/mkooshmanian/TGBS/archive/refs/tags/patch/tgbs-v${TGBS_VERSION}-k${LINUX_VERSION}.tar.gz;name=tgbs \
    file://fragments/tgbs.cfg \
"

SRC_URI += "${@bb.utils.contains('DISTRO_FEATURES', 'preempt-rt', \
    'https://cdn.kernel.org/pub/linux/kernel/projects/rt/6.18/older/patch-6.18.13-rt4.patch.xz;name=preempt-rt file://fragments/preempt-rt.cfg', \
    '', d)}"

SRC_URI[kernel.sha256sum] = "9106a4605da9e31ff17659d958782b815f9591ab308d03b0ee21aad6c7dced4b"
SRC_URI[tgbs.sha256sum] = "fcf96ce944f4bec96544197b2201f012a5be406c95196960f7e2d0dce6c84b1b"
SRC_URI[preempt-rt.sha256sum] = "df2a7c6a03eb7795a6cf73645c4e0461017222d22318fed38f34edfcc1842043"

S = "${WORKDIR}/linux-${LINUX_VERSION}"
B = "${WORKDIR}/build"

TGBS_PATCH_DIR = "${WORKDIR}/TGBS-patch-tgbs-v${TGBS_VERSION}-k${LINUX_VERSION}/patches"

# Start from the selected machine's minimal defconfig.  The kernel class runs
# olddefconfig after the fragments have been merged, filling unspecified
# symbols from their Kconfig defaults.
TGBS_MACHINE_DEFCONFIG ?= ""

SRC_URI += "${@'file://' + d.getVar('TGBS_MACHINE_DEFCONFIG') if d.getVar('TGBS_MACHINE_DEFCONFIG') else ''}"

# A BSP opting into this kernel supplies its defconfig. Other BSPs can use
# their own kernel provider without acquiring a dependency on our machines.
COMPATIBLE_MACHINE = "${@'.*' if d.getVar('TGBS_MACHINE_DEFCONFIG') else '^$'}"

KERNEL_CONFIG_FRAGMENTS = " \
    ${WORKDIR}/fragments/tgbs.cfg \
"
KERNEL_CONFIG_FRAGMENTS:append = "${@bb.utils.contains('DISTRO_FEATURES', \
    'preempt-rt', ' ${WORKDIR}/fragments/preempt-rt.cfg', '', d)}"

do_apply_tgbs_patches() {
    bbnote "Applying TGBS ${TGBS_VERSION} patch series"

    for patch in ${TGBS_PATCH_DIR}/*.patch; do
        bbnote "Applying $(basename ${patch})"
        patch -d ${S} -p1 < ${patch}
    done
}

addtask apply_tgbs_patches after do_patch before do_configure

do_configure:prepend() {
    install -m 0644 ${WORKDIR}/${TGBS_MACHINE_DEFCONFIG} ${B}/.config
    ${S}/scripts/kconfig/merge_config.sh -m -O ${B} \
        ${B}/.config ${KERNEL_CONFIG_FRAGMENTS}
}

do_configure:append() {
    if ! grep -q '^CONFIG_TG_BANDWIDTH_SERVER=y$' ${B}/.config; then
        bbfatal "TGBS could not be enabled; check the dependencies in tgbs.cfg"
    fi

    if ! grep -q '^CONFIG_ROOT_TG_BANDWIDTH_SERVER=y$' ${B}/.config; then
        bbfatal "The root TGBS server could not be enabled; check the dependencies in tgbs.cfg"
    fi

    if ${@bb.utils.contains('DISTRO_FEATURES', 'preempt-rt', 'true', 'false', d)} \
       && ! grep -q '^CONFIG_PREEMPT_RT=y$' ${B}/.config; then
        bbfatal "PREEMPT_RT could not be enabled; check preempt-rt.cfg and the RT patch"
    fi
}

PROVIDES += "virtual/kernel"
