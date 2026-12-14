# meta-tgbs

Reusable Yocto/OpenEmbedded integration layer for TGBS.

## Layers and machines

The repository root is the reusable `meta-tgbs` layer. The optional
`meta-bsp` layer is supplied alongside it by the demo repository;
it is not part of this layer's Git repository. The core depends only on OE-Core; the reference
BSP depends on the core, never the reverse. Enable both for these machines:

* `qemuarm32`: QEMU ARM `virt` with PL011 and built-in VirtIO devices.
* `zybo-z7`: Digilent Zybo Z7 (Zynq-7000), using the upstream
  `xilinx/zynq-zybo-z7.dtb` and U-Boot's `xilinx_zynq_virt_defconfig`.

Both kernel configurations start from a machine-specific minimal defconfig;
common TGBS, PREEMPT_RT and optional debug fragments are merged afterward, then
`olddefconfig` fills unspecified symbols from their Kconfig defaults.
Machine defconfigs live in `recipes-kernel/linux/files/machines/` in that BSP, while
reusable feature fragments live in `recipes-kernel/linux/files/fragments/`.
Programmable-logic IP for the Zybo Z7 should be enabled in a separate kernel
fragment and described by a matching device-tree overlay.

## Runtime control

### Shared static root filesystem

The demo image inherits the generic `rootfs-overlay` class, enabling
`read-only-rootfs` and installing `rootfs-overlay-init`. The demo distro
selects persistent storage and generates `/etc/rootfs-base-id` from the
base's file contents and metadata. Both targets
use a WIC disk: QEMU has a root partition and an ext4 overlay partition, while
Zybo also has a boot partition. The overlay partition is labelled
`tgbs-state`; `TGBS_STATE_SIZE` controls its initial size in MiB (default: 16
on Zybo, 256 on QEMU). On Zybo, `tools/upload-sdcard.sh` expands partition 3
and its ext4 filesystem to fill the remaining SD-card space after flashing.
The generated WIC therefore only needs a small empty store. Flashing it with
another tool leaves that initial size until the partition and filesystem are
expanded separately. QEMU keeps its allocated capacity between launches.

Boot uses `init=/sbin/rootfs-overlay-init`. Before the real init, the pre-init mounts
the overlay partition at `/var/lib/tgbs`, creates the system overlay, and
retains a non-recursive read-only bind of the static image at
`/run/system/rootfs/base`. A private tmpfs `/run` is installed before init and
kept by SysV. The store and base are moved into the final root before
starting init. The early init uses mount-move and chroot, supporting a disk
root and an initial initramfs root; it does not depend on TGBS.

The machine configurations select the pre-init in the QEMU kernel command line
and the Zybo U-Boot extlinux configuration, and set the default overlay partition
size. Images for these machines should inherit `rootfs-overlay` to install
the early init. The distro or local.conf selects its storage policy.

```text
/run/system/rootfs/base/              read-only shared base
/var/lib/tgbs/                     writable ext4 data partition
├── rootfs-id                      identity of the associated base
└── overlays/
    ├── system/
    │   ├── upper/
    │   └── work/
    └── containers/
        └── NAME/
            ├── upper/
            ├── work/
            └── lock
```

The host can inspect every upper through this store. Containers see only their
own merged filesystem: the base has an empty store mountpoint and their private
`/run` does not expose the host base or runtime markers. Host changes are not
inherited by containers. Build shared configuration into the image.

By default, a domain name identifies persistent storage. Stopping the domain
removes its cgroup and runtime marker, but retains its upper and work directory.
The domain runner is the host process that starts and manages the container. It
holds an exclusive storage lock through cleanup. OverlayFS also rejects active
upper/work sharing. `tgbsctl run --ephemeral ...` uses a
private tmpfs upper without changing the stored persistent upper. The domain
names `channels` and `rootfs` are reserved.

The system upper persists across reboots, as do container files outside volatile
mounts. `/run`, `/tmp`, and `/var/volatile` (including `/var/log`) remain
volatile on both the host and containers. Dropbear's key under
`/var/lib/dropbear` is persistent on the host.

Preserve a disk file to reuse its state between QEMU launches. Do not use
QEMU's snapshot mode to validate persistence across separate launches.

A missing/unmountable data volume stops boot before init. The default device
is `LABEL=tgbs-state`; `overlay.state=/dev/...` can override it (`tgbs.state=` remains accepted) on the kernel
command line. No device is formatted at boot. Persistent domain startup refuses
a missing, non-ext4, read-only or mismatched store rather than writing into the
host overlay. Do not change a base or an upper directly while its overlay is
mounted. There is no runtime storage reset command in this version; back up and
reset storage only with the corresponding overlay stopped (the system upper
requires an offline reset).

The pre-init adjusts `/etc/fstab` and `/etc/default/rcS` in the system upper so
SysV treats its root as writable and does not fsck the overlay. The original
configuration remains in the static image. Other images using this runtime
should inherit `rootfs-overlay`, provide the data partition and select the pre-init.
For an initial initramfs used as the final root, select the early init with
`rdinit=/sbin/rootfs-overlay-init` instead of `init=`. Merely configuring
`INITRAMFS_IMAGE` does not mean that it is the final root.

#### Base identity and image updates

When `ROOTFS_BASE_ID_ENABLED = "1"`, the `rootfs-overlay` image class runs
`rootfs_base_id` during rootfs post-processing. This function writes a SHA-256 identifier to
`/etc/rootfs-base-id`, using the base's paths, file contents, types, ownership,
permissions, symlink targets and device numbers. Modification times and the
identifier file itself are excluded. This identifies the built base; it is
separate from the partition UUID and is not an integrity check recalculated
at boot. Changes made through the system or container uppers do not change it.

At first boot, `rootfs-overlay-init` records that identifier in
`/var/lib/tgbs/rootfs-id` before creating the overlays. This associates all
system and container uppers on the data partition with one base. On subsequent
boots, the pre-init compares the stored identifier with the image's identifier
before mounting the system overlay. A mismatch stops boot before the real init
with `persistent overlays belong to another rootfs image`. `tgbsctl` also
checks this association before starting a persistent container. An existing
overlay store without an identifier is refused rather than adopted silently.

The check prevents old uppers from being reused automatically with a changed
base: a copied-up library can hide an updated library, and a whiteout can hide
a file introduced by the new image. There is no automatic migration or
deletion of old uppers. Updating the base while keeping the data partition
therefore requires an explicit migration or an offline reset of its overlays.
Changing only the stored identifier bypasses the check without making the old
uppers compatible. Replacing or reflashing the entire generated WIC image
provides a fresh empty data partition and resets both system and container state.

On a running target, inspect the two identifiers with:

```sh
cat /run/system/rootfs/base/etc/rootfs-base-id
cat /var/lib/tgbs/rootfs-id
```

Use the identifier from the shared base: `/etc/rootfs-base-id` in the running
system is visible through the system overlay and could have been overwritten
in its upper.

#### Configuring storage without changing libtgbs

Set integration variables in the distro configuration or `local.conf`, where
both the package recipes and image class can see them. Setting them only in
an image recipe does not configure the library recipe.

| Variable | Generic default | Purpose |
| --- | --- | --- |
| `ROOTFS_OVERLAY_STORAGE` | `tmpfs` | `tmpfs` or `persistent` system uppers |
| `ROOTFS_OVERLAY_RUNTIME` | `/run/system/rootfs` | Directory retaining `base/` |
| `ROOTFS_OVERLAY_STORE` | `/var/lib/overlay` | System upper/work store |
| `ROOTFS_OVERLAY_DEVICE` | `LABEL=overlay-state` | Device for persistent storage |
| `ROOTFS_OVERLAY_FSTYPE` | `ext4` | Persistent system store filesystem |
| `ROOTFS_OVERLAY_SIZE` | empty | Optional tmpfs capacity, e.g. `128M` |
| `ROOTFS_OVERLAY_NEXT_INIT` | `/sbin/init` | Init to execute after switching root |
| `ROOTFS_OVERLAY_ID_CHECK` | `1` for persistent, otherwise `0` | Verify system store identity |
| `ROOTFS_BASE_ID_ENABLED` | follows system identity check | Generate the base fingerprint |
| `ROOTFS_BASE_ID_FILE` | `/etc/rootfs-base-id` | Fingerprint path in the base |
| `TGBS_ROOTFS_BASE` | `${ROOTFS_OVERLAY_RUNTIME}/base` | Immutable container base |
| `TGBS_ROOTFS_STORE` | `${ROOTFS_OVERLAY_STORE}` | Reusable container upper/work store |
| `TGBS_ROOTFS_STORAGE` | `${ROOTFS_OVERLAY_STORAGE}` | Expected store: tmpfs or persistent ext4 |
| `TGBS_ROOTFS_ID_CHECK` | `1` for persistent, otherwise `0` | Verify container store identity |

For example, the other image's volatile policy can be selected with:

```bitbake
ROOTFS_OVERLAY_STORAGE = "tmpfs"
ROOTFS_OVERLAY_STORE = "/var/lib/overlay"
ROOTFS_OVERLAY_SIZE = "128M"
```

The library header and early-init script are generated from these settings.
The library requires the declared mounts but does not install or depend on a
specific early-init implementation. The image class installs the generic early
init; `tgbs-runtime-init` only prepares cgroups and channels. `tgbs-rootfs`
remains a compatibility alias for images that used that class previously.

Without `--ephemeral`, a named container reuses its upper between instances:
with tmpfs this lasts until reboot; with persistent ext4 it survives reboot.
`--ephemeral` creates an instance-private upper, including after reset, and
leaves any reusable upper untouched. In a fully volatile profile no fingerprint
is generated or required by default, provided the base stays immutable during
the boot. Persistent profiles keep identity checks enabled by default.

System and container storage can be configured independently. The generic early
init mounts and initializes the **system** store only. If a distinct container
store is selected, the image must supply that mounted store and, when identity
checking is enabled, its `rootfs-id` marker before domains start. A persistent
container store requires `ROOTFS_BASE_ID_ENABLED = "1"` even when the system
upper is volatile. Missing or incorrect mounts fail instead of silently writing
into the host overlay.

The new `/etc/rootfs-base-id` filename and early-init executable are part of a
new base image. Existing persistent stores still require an explicit offline
migration or reset when that image's fingerprint changes. No stored data is
automatically deleted or adopted.

#### Checking persistence

To check persistence on the target, create a host file, then enter `self`:

```sh
echo host > /home/root/host-test
tgbs-demo-self start
```

Inside `self`, the host file is absent. Create a separate container file:

```sh
test ! -e /home/root/host-test
echo container > /home/root/container-test
exit
```

Starting `self` again restores `container-test`. Rebooting restores both files
in their respective roots. The host can inspect the container's stored file at
`/var/lib/tgbs/overlays/containers/self/upper/home/root/container-test`;
`/run/system/rootfs/base/home/root/host-test` remains absent. For a temporary
domain, add `--ephemeral` to a `tgbsctl run` command; it starts from the base
and discards its changes at exit without resetting the persistent upper.

### Domain startup

The host stores each domain's metadata and control socket under
`/run/tgbs/domains/NAME`. The `domains/` directory remains in place as domains
come and go. Channel data lives separately under `/run/tgbs/channels`.
When upgrading an older runtime in place, stop the running domains before
replacing the tools. Relaunching the domains creates their metadata at the
new location.

The kernel enables `CONFIG_ROOT_TG_BANDWIDTH_SERVER`. During early init, the
root server is configured with a 100 ms period (`cpu.period_us=100000`) and
reclaim enabled (`cpu.reclaim=1`). Its per-CPU runtime is calculated by the
kernel from the bandwidth remaining after child reservations. Init checks both
settings before reporting that the runtime is ready.

The image integration mounts a unified cgroup v2 hierarchy and enables the
`cpu`, `cpuset`, `memory`, and `pids` controllers. `tgbsctl` creates one direct
child of the cgroup root per managed workload and can configure its temporal
contract, CPU placement, resource limits, and optional DEADLINE bandwidth
reclaim:

```sh
tgbsctl run --name worker --hostname worker --runtime-us 20000 --period-us 100000 \
    --cpus 0 --reclaim false --memory-max 268435456 --pids-max 128 \
    /usr/bin/worker

tgbsctl set worker cpus 0-1
tgbsctl set worker cpus inherit
tgbsctl set worker reclaim true
tgbsctl set worker memory-max 536870912
tgbsctl set worker pids-max max

tgbsctl attach worker
```

Before starting the entrypoint, libtgbs saves the initial resource contract in
`/run/tgbs/domains/NAME/contract`. This applies to `tgbs-launcher`, `tgbsctl run`, and
direct `tgbs_domain_run()` callers. The file is published atomically with mode
`0444`, after resource configuration succeeds and before named controls become
available. Failure to capture or publish the contract fails domain startup.

The contract uses a versioned `key=value` text format. For example:

```text
format=1
runtime_us=20000
period_us=100000
cpus=0
reclaim=0
memory_max=268435456
pids_max=128
```

`runtime_us` is the default CPU runtime. Any per-CPU overrides are recorded as
additional `cpu_runtime_us=CPU RUNTIME_US` lines, ordered by CPU ID; no lines
means no overrides. `cpus=inherit` preserves the startup request to use the
parent's effective CPUs, rather than freezing its resolved CPU list. Explicit
CPU lists are recorded from `cpuset.cpus`, without filtering out offline CPUs.
`reclaim` records the actual initial `0` or `1`, including when the caller
leaves the kernel default unchanged. Memory and PID limits use decimal values
or `max` for unlimited. Entry arguments, filesystem mounts, and storage contents
are outside this resource contract.

Resource setters, including `tgbsctl set`, change only the current cgroup
configuration and never rewrite the initial contract. Observation still reads
the current configuration from cgroupfs. The contract is volatile: normal
domain cleanup removes it, including after a failed startup. If cgroup cleanup
fails, it remains with the other ownership metadata.

#### Domain identity

Every container has a private `/run/tgbs/self` file containing its TGBS domain
name followed by a newline. This is the name accepted by `tgbsctl inspect`
and can differ from the container's hostname. The file is created on launch
and recreated on reset.

In C, `tgbs_is_domain()` checks the caller's domain identity.
`tgbs_is_privileged_domain()` also checks the domain's launch profile.

#### Privileged domains

The host can delegate TGBS management when launching a domain:

```sh
tgbsctl run --name monitor --privileged --runtime-us 10000 --period-us 100000 /bin/sh
```

Set `"privileged": true` on the domain in a launcher configuration. In C, set
`privileged = 1` in the domain spec passed to `tgbs_domain_run()`. The profile
adds a read-only mount of the host's `/run/tgbs/domains`. Domains created after
launch become visible through that mount. Channels continue to follow their
source and destination assignments.

From that domain, `tgbsctl list` and `inspect` return host snapshots for managed
domains. The `Profile` line in `inspect` shows `standard` or `privileged`.
`tgbs-top` shows domain totals. Run `tgbs-top` on the host for live
per-task CPU and context-switch samples. The socket limits each snapshot to
64 KiB, including the lists of host PIDs.

The observation client uses `/run/tgbs/self` to find the calling domain's
runner socket. It selects the privileged client when that domain has a
privileged profile in the mounted metadata.
The runner checks the caller's identity and the host's domain metadata
for authorization.

#### Permissions by caller

| Operation | Host | Privileged container | Standard container |
| --- | --- | --- | --- |
| Create a domain (`run` or `tgbs-launcher`) | Yes | No | No |
| List and inspect TGBS domains (`list`, `inspect`) | All domains | All domains | No |
| Observe CPU activity with `tgbs-top` | Domain totals and per-task samples | Domain totals | No |
| Update a named domain's resources (`set NAME`) | Yes | Yes | No |
| Pause or resume a named domain (`pause NAME`, `resume NAME`) | Yes | Yes | No |
| Restart a named domain (`reset NAME [--keep]`) | Yes | Yes | No |
| Terminate a named domain (`kill NAME`) | Yes | No | No |
| Pause or restart the calling domain (`pause --self`, `reset --self [--keep]`) | — | Own domain | Own domain |
| Reboot the host | Via the host init | `reset --host` | No |
| Attach a shell or execute a command in a domain (`attach NAME`, `tgbs_domain_exec()`) | Yes | No | No |
| Create or delete a channel (`channel create`, `channel delete`) | Yes | No | No |
| List and inspect channels (`channel list`, `channel inspect`) | All channels | Assigned channels | Assigned channels |
| Send or receive channel messages | With endpoint permissions | As assigned source or destination | As assigned source or destination |

Privileged requests that change a named domain go through that domain's
`control.sock` and require its runner to be active. A named reset also
requires a live runner when requested from the host. The host can terminate
orphaned domains directly. A domain that pauses itself needs the host or
another privileged domain to resume it.

#### Reset and recovery

From the host, restart a domain's original entrypoint with:

```sh
tgbsctl reset worker
tgbsctl reset worker --keep
```

From a standard or privileged domain, use `tgbsctl reset --self` to restart
its own entrypoint. Add `--keep` to retain its current resource settings.
Every container sees its own runner socket at `/run/tgbs/control.sock`. The
runner checks the caller's cgroup and PID namespace before accepting a
self-reset request. The requesting process is terminated during the reset.

A privileged domain can also run `tgbsctl reset --host` to request a system
reboot. Its runner authenticates the calling domain and invokes the host's
`/sbin/reboot` through the host init's normal shutdown path.

In C, pass `NULL` for the domain name with `TGBS_DOMAIN_SELF` or
`TGBS_RESET_HOST`. `TGBS_DOMAIN_SELF` can be combined with `TGBS_RESET_KEEP`.

The C API is `tgbs_domain_reset(name, flags)`: pass `0` to restore the initial
contract, or `TGBS_RESET_KEEP` to use the current contract. Both operations are
synchronous: success means resource configuration and entrypoint exec succeeded,
not that the application is ready. A nonzero application exit after exec is an
ordinary domain exit, rather than a reset startup failure. Resets require the
original domain runner to remain alive. This works with direct library callers,
`tgbsctl run`, and detached runners started by `tgbs-launcher`.

Before stopping processes, the runner captures the complete current resource
contract in `/run/tgbs/domains/NAME/contract.saved`, using the same format and mode `0444`
as the initial contract. The initial `contract` is never rewritten. Snapshot
publication or contract-read failures leave a running instance untouched. Once
the selected contract has been read, the runner stops every process,
including attached shells, removes the old cgroup, and makes a real launch
attempt. There is no separate admission dry run. Recreating the cgroup removes
per-CPU overrides introduced by earlier resource changes.
Before removing the old cgroup, the runner explicitly zeros its default
and per-CPU runtimes. Removing the directory alone does not synchronously
release the CPU controller's task group; retaining its reservation during the
new launch could otherwise cause an admission failure.

`--keep` captures configured CPU placement from `cpuset.cpus`, including offline
CPUs, rather than `cpuset.cpus.effective`. The initial contract retains its
original `inherit` intention; a normal reset resolves that against the parent's
current effective CPUs. Both modes reuse the original entrypoint, arguments,
hostname, and bind specifications. Persistent upper contents are retained.
Ephemeral upper contents and private `/run`, `/tmp`, and `/var/volatile` mounts
are recreated. A reset of a paused instance starts the replacement unpaused.
A kept contract with zero runtime on every effective CPU fails with `EAGAIN`,
since the replacement needs CPU time to reach exec.

During replacement, `list`, `inspect`, and `tgbs-top` report `resetting`. If
resource configuration, mount setup, or exec fails, the runner cleans up the
failed instance and reports `reset_failed`, with no running entrypoint. This is
a retained logical domain, not a frozen process. `tgbsctl inspect NAME` exposes
the last reset error; the C snapshot provides `reset_errno`. If cleanup itself
fails, remaining resources are retained for subsequent cleanup attempts.

From `reset_failed`, the caller can retry `reset --keep` with the saved pre-reset
contract, retry a normal `reset` after changing the system, or `kill` to abandon
the domain and clean it up. Failed retries never overwrite `contract.saved`.
After a successful recovery, the next reset captures the then-current contract.
`set`, `pause`, `resume`, and `attach` cannot run an instance in `reset_failed`.

Named reset and kill requests use the private `/run/tgbs/domains/NAME/control.sock`
handled by the existing runner. `control.lock` serializes lifecycle changes with resource
setters; operations competing for this lock return `EBUSY`. Generation checks
reject queued reset requests targeting an instance already replaced by another
reset. A `state` marker records the runner PID/start time, lifecycle state,
last reset error, and generation; observations verify the runner's identity
before using its reset state. With a live runner, named `kill` waits for
cleanup even when no entrypoint exists. Cancellation through the original run's
`cancel_fd` also terminates a domain waiting in `reset_failed`.

#### Observing and changing resources

`list` separates the default runtime (`DEFAULT_US`) from the runtime of the
effective CPUs (`RUNTIME_US`). Uniform effective runtimes appear as one value;
different runtimes appear as `0=40000,1=20000`. `inspect` labels the default
runtime and default budget explicitly and lists the resolved runtime
and budget for every possible CPU, including CPUs which are offline or outside
the domain's cpuset. CPUs without an override inherit the default runtime.
The total budget sums the runtimes of the effective CPUs, applying overrides
only to CPUs in `cpuset.cpus.effective`. The legacy scalar format is also
accepted. `run --runtime-us` continues to take one default runtime.

For example, with a 100000 us period, default runtime 65000 us, CPU 0 runtime
40000 us and CPU 1 runtime 20000 us, the total budget is 20% if only CPU 1 is
effective. Enabling both CPUs makes it 60%. The default's 65% is used only on
CPUs without an override. Disabled CPUs retain their configured runtime but
do not contribute to the total budget in `inspect`, `list`, or `tgbs-top`.

`set NAME runtime-us VALUE_US` updates the default runtime, preserving existing
per-CPU overrides. A comma-separated list instead sets every possible CPU's
runtime in ascending CPU ID order, preserving the default. Its length must
match `/sys/devices/system/cpu/possible`, including offline CPUs and CPUs
excluded from the domain's cpuset. Each value must be between zero and the
current period. `runtime` remains an alias for `runtime-us`.

```sh
tgbsctl set worker runtime-us 20000
# On a two-CPU machine: CPU 0 gets 10000 us, CPU 1 gets 30000 us.
tgbsctl set worker runtime-us 10000,30000
tgbsctl inspect worker
```

Lists are validated before writing. If the kernel rejects an update, `tgbsctl`
attempts to restore the previous per-CPU configuration and reports any restore
failure. Updates use separate kernel writes for each CPU.

`attach NAME` opens a new `/bin/sh` in a running domain using the calling
terminal or standard input/output. The shell joins the domain's PID, mount,
UTS, IPC, and cgroup namespaces and enters its existing root filesystem. It is
created directly in the same TGBS cgroup, sharing the temporal budget, CPU
placement, memory limit, and PID limit with the workload. As with `run`,
`CAP_SYS_ADMIN` is removed and `no_new_privs` is enabled before executing the
shell. Run this command as root on the host.

Use `exit` or Ctrl-D to leave the attached shell; the main process keeps
running. The command returns the shell's exit status. A paused domain must be
resumed before attaching. If the main process exits, the existing runner
cleans up the domain, including attached shells.

`tgbsctl pause --self` uses the calling domain's runner socket at
`/run/tgbs/control.sock`. The runner checks that the caller belongs to the
domain it manages, then freezes the entire domain, including the requesting
process. The caller continues after the host or another privileged domain
runs `tgbsctl resume NAME`. In C, use `tgbs_domain_pause(NULL, TGBS_DOMAIN_SELF)`
for a self-pause or `tgbs_domain_pause(name, 0)` to pause a named domain.

`run --bind SOURCE:DESTINATION[:ro|rw]` shares an existing host file or directory
with the container. Both paths must be absolute; missing parent directories
and a destination mountpoint of the appropriate type are created automatically.
Repeat `--bind` to share several paths.
For example, `--bind /home/root/toto:/home/root/toto` exposes the directory at
the same path on both sides, while `--bind /data/shared:/mnt/shared:ro` gives the
container read-only access at a different path. The default is `rw`, subject
to the source filesystem's permissions and existing read-only restrictions.

For a single file, `--bind /etc/app.conf:/etc/app.conf:ro` preserves its path
and makes it read-only inside the container. A file bind retains the original
inode: if the host replaces the file, restart the container to bind the
replacement, or share its parent directory so replacements remain visible.

Bind mounts share the original files, independently of the container overlay;
writes through a writable bind are immediately visible on the host and in
other containers binding the same source. Only the source path's mount
is cloned, without its submounts. The container bind has private propagation
and uses `nosuid,nodev`; `ro` affects only that bind, leaving the host mount
unchanged. Sources are retained as detached mounts before rootfs setup, and
installed before application privileges are reduced. Destination components
must not be symlinks or `.`/`..`, and destinations must be unique. `/dev`,
`/proc`, `/sys`, `/run/tgbs` and `/run/lock` and their subtrees are reserved for
the runtime; `/` and `/run` themselves cannot be replaced. Other destinations
under `/run` are allowed.

`run` uses `clone3(CLONE_INTO_CGROUP)` to create the command directly in its
configured TGBS cgroup and as PID 1 in new PID, mount, UTS, IPC, and cgroup
namespaces. The static image at `/run/system/rootfs/base` is the lower layer of
an overlayfs whose writable upper is persistent by default. Startup fails if
the base is unavailable or writable. Applications see
a writable root; writes outside explicitly shared bind paths stay in
their own upper. Mount propagation is private; `/proc`, `/tmp`, and
`/run` are private mounts, `/sys` is read-only, and `/dev` keeps the host device
view for prototype compatibility. The cgroup namespace makes the domain appear
as `/` in `/proc/self/cgroup` and provides a read-only, domain-rooted cgroup2
view on `/sys/fs/cgroup`.
After preparing these privileged resources and optionally setting the hostname,
`tgbsctl` removes `CAP_SYS_ADMIN` from the command's capability sets and
bounding set, then enables `no_new_privs` before `exec`.

The private `/run/tgbs/channels` contains only channels whose source or one of
the destinations matches the domain. Contracts and lifetime locks are read-only.
For a queuing source, `source.lock` is writable while the endpoint directory is
read-only; for a destination, the endpoint and `destination.lock` are writable
while `source.lock` is read-only. Both views refer to the same underlying
AF_UNIX socket directory. A domain may be both the source and destination of a
channel; in that case both role-specific views are writable, allowing a local
loopback channel without changing the application interface. For sampling,
the source owns the writable endpoint and destinations see it read-only;
`source.lock` is writable only for the source. All sampling participants share
the same directory containing the latest published message.

CPU placement uses the standard `cpuset.cpus` CPU-list syntax. `inherit`
restores the cgroup root's current effective CPU list; this works for populated
domains, for which the kernel may reject an empty `cpuset.cpus`. Boolean reclaim
values accept `0`, `1`, `false`, and `true`.

`memory-max` is expressed in bytes and `pids-max` as a task count. Both
accept a strictly positive integer or `max`, which is also the default when the
corresponding `run` option is omitted. `inspect` reports their limits and
current usage, together with the peak memory usage.

`run --cpus` applies the CPU placement before the non-zero temporal contract,
so the kernel admission test sees the intended CPUs. With TGBS 1.4, a later
`set NAME cpus ...` updates the active per-CPU servers but does not rerun the
bandwidth admission test transactionally. Dynamic placement changes must
therefore keep the sum of overlapping reservations within the configured
DEADLINE bandwidth limit.

## Communication channels

`tgbsctl` manages immutable, unidirectional channel contracts independently
from TGBS domains:

```sh
tgbsctl channel create \
    --type queuing \
    --name command \
    --source producer \
    --destination consumer \
    --max-message-size 256

tgbsctl channel list
tgbsctl channel inspect command
tgbsctl channel delete command
```

Use `host` or its alias `system` as a source or destination to designate the
host in either a queuing or sampling contract. Contracts store and display
the canonical name `host`. Existing contracts using `system` are read as `host`.
Both `host` and `system` are reserved container
names: `tgbsctl run --name system` and `tgbsctl run --name host` are rejected.
Host programs access `/run/tgbs/channels` directly through
`libtgbscomm` with the appropriate filesystem permissions. The host participant
does not require a managed cgroup, and an unrelated cgroup named `host` or `system` is
ignored by channel participant checks. Open host handles still prevent channel
deletion through `lifetime.lock`.

Channels must be created before their participating domains are started. Each
creation gets a unique generation, so deleting and recreating the same name
still produces a distinct channel instance. The queuing runtime layout is:

```text
/run/tgbs/channels/NAME/
├── contract                 # root-owned, mode 0444
├── lifetime.lock
└── endpoint/
    ├── source.lock
    ├── destination.lock
    └── channel.sock         # present while the destination is open
```

The contract records the type, name, generation, source, destination(s), and
`max_message_size`. `--type` is required and accepts `queuing` or `sampling`.
There is no in-place update command: changing these values requires deleting
and recreating the channel. The channel directory is mode `0555`, but this is not intended to
prevent the trusted host administrator from changing it manually.

Every library handle holds a shared `lifetime.lock`; deletion requires its
exclusive lock and is therefore refused while a handle is open. Deletion is
also refused while any participant cgroup is populated. Creation, deletion,
and participant startup share a topology lock so that these checks cannot race.

`libtgbscomm` provides separate APIs in `<tgbs/queuing.h>` and
`<tgbs/sampling.h>`. Both use the common direction constants from
`<tgbs/types.h>`. The queuing data path is:

```c
#include <tgbs/queuing.h>

tgbs_queuing_channel_t *rx;
unsigned char message[256];
size_t length;

if (tgbs_queuing_channel_open("command", TGBS_CHANNEL_DESTINATION, &rx) == -1)
        /* handle errno */;

if (tgbs_queuing_channel_receive(rx, message, sizeof(message), &length,
                               100000) == -1) /* wait up to 100 ms */
        /* handle errno */;

tgbs_queuing_channel_close(rx);
```

The source takes the exclusive `source.lock` and uses an unnamed AF_UNIX
`SOCK_DGRAM` socket. The destination takes the exclusive `destination.lock`
and binds `channel.sock`; a second open for the same direction fails with
`EADDRINUSE`. A stale socket left by a crashed destination is removed only
after acquiring `destination.lock`. Open only prepares the local endpoint; the
source may open before the destination, provided the channel contract exists.
Each send attempt associates the source socket with `channel.sock`, so
`POLLOUT` can account for the destination queue as well as the sender buffer.
This does not turn the datagram channel into a stream. Association is refreshed
at every attempt, without a shared userspace connection flag; retrying send
after destination recreation does not require reopening the source. A pending
send may select the new destination when it retries.

Each successful send is one complete, nonempty message. The library caches and
enforces `max_message_size` when the handle is opened. A receive buffer that
is too small consumes the datagram and returns `EMSGSIZE` together with its
original size. The underlying file descriptor is available through
`tgbs_queuing_channel_fd()` for use with `poll()`/`epoll()`.

Send and receive take an `int64_t timeout_us` argument. Zero means no waiting
(`EAGAIN` if the queue is full or empty); a positive value means passive waiting
for that many microseconds (`ETIMEDOUT` on expiration); `TGBS_TIMEOUT_INFINITE`
means passive waiting without a time limit. Other negative values and durations
not representable by the platform wait timeout return `EINVAL`.
An absent, closed or disconnected destination returns `ENOTCONN` from send
immediately, including with an infinite timeout. No message is retained for
later delivery. Native unavailable-peer errors are normalized to `ENOTCONN`;
permission and resource errors are preserved. The demo opens both local
endpoints directly and retries send on `ENOTCONN` until the receiver is ready.
It explicitly uses infinite waits for queue space/data availability.

The backend first attempts I/O with `MSG_DONTWAIT`; on `EAGAIN`, it waits
passively in `ppoll()` for `POLLIN`/`POLLOUT`, unless the timeout is zero.
Signal interruptions and readiness races with other callers are retried using
the remaining duration from a single per-call `CLOCK_MONOTONIC` deadline.
Timer granularity and scheduling (including TGBS windows) can delay the actual
return beyond the requested duration. Concurrent calls on a shared handle,
including across `fork()`, have independent deadlines; they compete for
messages/space with no fairness guarantee. Socket timeout options and
`O_NONBLOCK` are not modified by I/O. Callers must not close the handle or
reconnect or shut down its socket while an operation is in progress.
Sampling API and behavior are unchanged.

AF_UNIX does not provide a per-socket limit or an exact status counter in
messages. Queuing contracts do not include `max_nb_message`.
This does not mean unlimited capacity: Linux still applies its internal socket
buffer and AF_UNIX datagram queue limits, so send can also need a timeout.
`tgbs_queuing_channel_get_status()` reports whether a message is pending and
the size of the next message.

For queuing, the endpoint locks enforce one `libtgbscomm` source and one
destination. Mount namespaces hide unrelated channels and expose only the lock corresponding to
the domain's role as writable. Container processes cannot alter this view
because `CAP_SYS_ADMIN` is removed before the application starts. This does not
form a complete security boundary: the processes use the host root identity
and retain the host device view. The overlay is intended to prevent
accidental host filesystem modification, not to contain a malicious workload.
No credential passing or `SO_PASSCRED` is used.

The locks prevent independent opens for the same role, rather than preventing
multiple processes from using a handle inherited through `fork()`. Such
processes share the socket and its queue. Descriptors are close-on-exec, and
closing an inherited destination handle unlinks the socket path.

Opening a channel through the wrong typed API returns `EPROTOTYPE`.

### Sampling channels

```sh
tgbsctl channel create \
    --type sampling \
    --name position \
    --source producer \
    --destination display \
    --destination recorder \
    --max-message-size 256 \
    --refresh-period-us 100000
```

Sampling accepts between 1 and 64 distinct destinations and requires a positive
refresh period in microseconds or `-1` for no expiration, common to all subscribers.
A finite period must fit in a 64-bit nanosecond duration. Use
`--refresh-period-us -1` with `tgbsctl`, or `"refresh_period_us": -1` in the
launcher JSON configuration. In the C API, set `refresh_period_us` to
`TGBS_CHANNEL_REFRESH_INFINITE` (`UINT64_MAX`). Queuing accepts exactly one destination and
rejects a refresh period. Both types support message sizes up to
`INT_MAX - 32` bytes.

`list` and `inspect` show the type, all destinations, and the sampling refresh
period and whether the data endpoint is present. Creation and deletion check
every participant's cgroup. Sampling creates the contract, `lifetime.lock`, and
`endpoint/source.lock`. The `endpoint/sample` file appears on the first
publication; there is no destination lock or socket.

The sampling API uses an opaque `tgbs_sampling_channel_t`, with
`tgbs_sampling_channel_open()`, `write()`, `read()`, and `close()` functions
(all prefixed `tgbs_sampling_channel_`). Processes may open the same source or
destination independently, or use handles inherited through `fork()`. Each
handle holds a shared lifetime lock and uses close-on-exec descriptors.

The sample file contains an unsigned 64-bit little-endian `CLOCK_MONOTONIC`
timestamp in nanoseconds, followed by the message bytes. The message length
is the file size minus the 8-byte timestamp. The maximum size in the contract
applies to the message alone. The clock is shared by the TGBS domains and is
unaffected by changes to the system's wall-clock time.

Each write takes `source.lock` for the duration of publication, writes a unique
temporary file in the endpoint directory, records the timestamp after copying
the payload, and atomically replaces `sample` with `renameat()`. The published
file is read-only and is never modified in place by the library. Concurrent
source processes or threads are serialized; readers do not take a lock. A
reader opens `sample` for each call and obtains both its size and contents
from that descriptor, so it sees a complete version even during publication.
Reads do not consume the message or refresh its timestamp.

A read succeeds with `TGBS_SAMPLING_VALID` when the message age is strictly
less than `refresh_period_us`. An expired message remains readable, with
`TGBS_SAMPLING_INVALID`. With `refresh_period_us` set to `-1`, published messages
never expire and reads return `TGBS_SAMPLING_VALID` regardless of their age.
Before the first publication, reads return `ENODATA`.
A buffer that is too small returns `EMSGSIZE` and the required message length;
the stored value is unchanged. Invalid file sizes or timestamps return
`EPROTO`. Read on a source or write on a destination returns `EINVAL`.

```c
#include <tgbs/sampling.h>

tgbs_sampling_channel_t *rx;
unsigned char message[256];
size_t length;
tgbs_sampling_validity_t validity;

if (tgbs_sampling_channel_open("position", TGBS_CHANNEL_DESTINATION, &rx) == -1)
        /* handle errno */;

if (tgbs_sampling_channel_read(rx, message, sizeof(message), &length, &validity) == -1)
        /* handle errno */;
else if (validity == TGBS_SAMPLING_INVALID)
        /* handle expired data */;

tgbs_sampling_channel_close(rx);
```

Closing a handle does not remove the last value, including when the producer
exits. The value expires according to its timestamp unless the refresh period
is `-1`. Failed writes before publication preserve the previous value.
A process killed while preparing a
publication may leave a `.sample.tmp-` file; deleting an unused channel removes
its sample and reserved temporary files. Unrelated endpoint files are not
removed. Channel data lives under `/run` and is volatile across reboots.

## Runtime monitor

`tgbs-top` is a lightweight interactive CPU monitor limited to domains managed
by `tgbsctl` and to the tasks inside those domains:

```sh
tgbs-top
```

The first section shows every logical CPU and aggregates busy time into TGBS,
other, and idle shares. Domain rows show `TOTAL_BUDGET`, the reservation summed across
the effective CPUs, using each CPU's runtime override or the default, and a
`USE/BUDGET` bar. That bar compares
measured CPU consumption with the total reservation across the effective CPU
set; a full bar means that the domain consumed its complete reserved capacity
during the latest sample. Task rows show the scheduling policy, priority,
current CPU, CPU time consumed during the latest sample (`CPU ms`), and context
switches per second (`CSW/s`). CPU percentages use the same convention as
`top`: 100% is one fully occupied logical CPU.

Press `q` to leave the interactive view. For scripts or captures, use batch
mode, for example:

```sh
tgbs-top --batch --iterations 3 --delay 0.5
```
