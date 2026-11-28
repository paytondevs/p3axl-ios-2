#!/usr/bin/env python3
"""Build the minimal Apple Device Tree that the SWEET xnu needs to boot.

Only what the early boot path actually reads (see NOTES.md); every MMIO
address comes from a live FDT or the selected emulator profile. Usage:
  mkadt.py OUT.adt [--dump] [--qemu] [--highmem] [--bonito | --sargo [--lowmem]]

--sargo is the Pixel 3a (non-XL): same SDM670 board, RAM map, eMMC host and
Synaptics touch as bonito, but a 1080x2220 panel. It runs the same BONITO
kernel, so the root compatible keeps 'google,bonito' (the platform expert's
IONameMatch) and adds 'google,sargo' in front of it.
"""
import hashlib, os, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import adt  # noqa: E402

# Kernel-managed RAM: above every Qualcomm XPU carve-out (see NOTES.md)
PHYS_BASE = 0xb0000000
MEM_SIZE = 0x4d000000
# Panic log buffer, carved from the TOP of the dram range and exposed to XNU as
# /pram + /chosen/embedded-panic-log-size. Without it, pe_init.c's
# check_for_panic_log() leaves gPanicBase == 0, debug_log_init() bails out twice
# and the kernel hangs right after "kdp_core zlib memory" — reproduced on QEMU
# and independently on ios-fajita.
PANIC_LOG_SIZE = 0x100000
# --highmem (phone only): the whole upper DDR bank. The live FDT memory node is
# <0x80000000 2G>, <0x1_00000000 0xfcc00000>; every fixed reserved-memory
# carve-out is in the low bank and the dynamic pools are limited below 4G.
HIGH_PHYS_BASE = 0x100000000
HIGH_MEM_SIZE = 0xfcc00000
# Bonito candidate: the final contiguous /proc/iomem System RAM segment,
# aligned up to 32 MiB. It excludes the lower reserved holes and leaves a
# 1 MiB panic log at the top. Validate this range against an XNU build before
# booting; it is not a complete reconstruction of the live memory map.
BONITO_PHYS_BASE = 0xa6000000
BONITO_MEM_END = 0xf0000000
BONITO_MEM_SIZE = BONITO_MEM_END - BONITO_PHYS_BASE
# --sargo --bigmem: sargo's live /proc/iomem has ONE System RAM segment
# 0xa1c11000-0x17e2bffff (FDT memory: <0x80000000 2G> + <0x1_00000000
# 0x7e2c0000>, contiguous across 4G; every fixed reserved-memory region ends
# below 0xa1c11000). Use it from the bonito base up to 0x1_70000000 (3.16 GiB
# instead of 1.16 GiB); the ~226 MiB above stay free for the shim to move the
# payload to (shim/loader.c). Default for --sargo since 2026-11-28 (iOS
# userland boots in it, 1 and 6 cores); --lowmem selects bonito's window.
SARGO_BIG_MEM_END = 0x170000000
# /arm-io children are relative to this; it must not be 0 (serial_init bails)
SOC_BASE = 0x01000000

GICD, GICD_SIZE = 0x17a00000, 0x10000
GICR, GICR_SIZE = 0x17a60000, 0x100000
FB, FB_SIZE = 0x9c000000, 0x1700000
SWEET_ECID = 0x5357454554000001  # 'SWEET' + 1, synthetic
FB_W, FB_H, FB_STRIDE = 1080, 2400, 1080 * 4
# Bonito uses the same continuous-splash base, but a 1080x2160 command-mode
# panel and a 36 MiB reservation. The ABL splash stride is not confirmed; the
# current 4320-byte value is a shim-side candidate and must be checked on-device.
BONITO_FB_SIZE = 0x2400000
BONITO_FB_W, BONITO_FB_H, BONITO_FB_STRIDE = 1080, 2160, 1080 * 4
# Pixel 3a (sargo): `wm size` 1080x2220, synaptics_dsx Y axis 0..2219. Same
# 0x9c000000 splash base and stride assumption as bonito (unverified there too).
SARGO_FB_H = 2220
# Internal UFS host (ufshc@1d84000 "ufs_mem"); QEMU virt has none
UFS, UFS_SIZE = 0x01d84000, 0x3000
TIMEBASE = 19200000
VTIMER_INTID = 19
# QEMU virt (-M virt,gic-version=3 -cpu cortex-a76): GICD/GICR and the generic timer's CNTFRQ
QEMU_GICD, QEMU_GICR, QEMU_TIMEBASE = 0x08000000, 0x080a0000, 62500000
QEMU_VTIMER_INTID = 27

BOOT_MANIFEST_HASH = hashlib.sha384(b'sweet boot manifest').digest()

# The iOS userland is the iPhone X (iPhone10,3 / D22AP) IPSW. MobileGestalt
# derives product type, device class, home-button-less UI, artwork etc. from
# the root identity and /product of the real D22AP device tree. That tree is
# an Apple artifact (kept out of git): extract it from the IPSW with
#   tools/remotezip.py URL DeviceTree.d22ap.im4p DIR
#   ipsw img4 im4p extract DIR/Firmware/all_flash/DeviceTree.d22ap.im4p -o d22ap.adt
D22AP_ADT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '../research/ipsw-x/d22ap.adt')


def d22ap_product(path=D22AP_ADT):
    """/product properties of the real D22AP tree, without the syscfg
    placeholders iBoot would fill in (flag bit set) and the node bookkeeping."""
    if not os.path.exists(path):
        print(f'warning: {path} missing, no /product node', file=sys.stderr)
        return None
    root, _ = adt.parse(open(path, 'rb').read())
    for c in root.children:
        if dict((k, v) for k, f, v in c.props).get('name') == b'product\0':
            return [(k, v) for k, f, v in c.props if not f and k not in ('name', 'AAPL,phandle')]
    raise SystemExit(f'{path}: no /product node')

u32 = lambda *v: struct.pack('<%dI' % len(v), *v)
u64 = lambda *v: struct.pack('<%dQ' % len(v), *v)
cstr = lambda s: s.encode() + b'\0'


def node(name, props=(), children=()):
    n = adt.Node()
    n.props = [('name', 0, cstr(name))] + [(k, 0, v) for k, v in props]
    n.children = list(children)
    return n


def build(seed=None, qemu=False, highmem=False, bonito=False, sargo=False, bigmem=None):
    """Generate a Sweet, QEMU, highmem-Sweet, or experimental Bonito ADT.

    The Bonito profile uses the BONITO machine configuration. Several shared
    early bring-up implementations still carry SWEET names, but the device-tree
    root and CPU match IDs identify Bonito directly.
    """
    if sum((qemu, highmem, bonito, sargo)) > 1:
        raise ValueError('--qemu, --highmem, --bonito and --sargo are mutually exclusive')
    # sargo is the bonito board with a taller panel; reuse every bonito branch.
    bonito = bonito or sargo
    if bigmem and not sargo:
        raise ValueError('--bigmem needs --sargo')
    if bigmem is None:
        bigmem = sargo          # proven on the phone 2026-11-28; --lowmem = bonito's window
    phys_base, mem_size = (
        (BONITO_PHYS_BASE, SARGO_BIG_MEM_END - BONITO_PHYS_BASE) if bigmem else
        (BONITO_PHYS_BASE, BONITO_MEM_SIZE) if bonito else
        (HIGH_PHYS_BASE, HIGH_MEM_SIZE) if highmem else
        (PHYS_BASE, MEM_SIZE)
    )
    fb_size = BONITO_FB_SIZE if bonito else FB_SIZE
    fb_w = BONITO_FB_W if bonito else FB_W
    fb_h = SARGO_FB_H if sargo else BONITO_FB_H if bonito else FB_H
    fb_stride = BONITO_FB_STRIDE if bonito else FB_STRIDE
    # Carve the panic log off the top so the kernel never allocates over it.
    panic_base = phys_base + mem_size - PANIC_LOG_SIZE
    mem_size -= PANIC_LOG_SIZE
    gicd, gicr, timebase = (QEMU_GICD, QEMU_GICR, QEMU_TIMEBASE) if qemu else (GICD, GICR, TIMEBASE)
    seed = seed if seed is not None else os.urandom(64)
    phandle = iter(range(1, 1000))
    ph = lambda: ('AAPL,phandle', u32(next(phandle)))

    chosen = node('chosen', [
        ph(),
        ('dram-base', u64(phys_base)),
        ('dram-size', u64(mem_size)),
        ('random-seed', seed),
        ('debug-enabled', u32(1)),
        ('embedded-panic-log-size', u32(PANIC_LOG_SIZE)),
        ('firmware-version', cstr('sargo-shim' if sargo else 'bonito-shim' if bonito else 'sweet-shim')),
        ('system-firmware-version', cstr('sargo-shim' if sargo else 'bonito-shim' if bonito else 'sweet-shim')),
        # iBoot's SHA-384 of the boot manifest; /sbin/mount -P 1 exits unless
        # it exists (bind mounts /private/preboot/<hex>/usr/standalone/firmware,
        # tolerating a missing directory). Fixed stand-in value.
        ('boot-manifest-hash', BOOT_MANIFEST_HASH),
        # libimg4 (cryptexd) aborts "failed to get crypto algorithm" without
        # it; real A11+ device trees say sha2-384.
        ('crypto-hash-method', cstr('sha2-384')),
        # MobileGestalt's screen class: display-scale (u32, default 0) comes
        # from /chosen, the pixel size from IOMobileFramebuffer. Scale 0 makes
        # SpringBoard's FBSDisplayMode "infxinf@0x" invalid. 1080x2400 @3x =
        # 360x800 points (like iPhone X class devices).
        ('display-scale', u32(3)),
        # XNU derives IOPlatformUUID (gethostuuid) from these on arm; without
        # them CFPreferences cannot use kCFPreferencesCurrentHost (no ByHost
        # files), so e.g. DataMigration never records LastSystemVersion and
        # migrates on every boot. Synthetic ECID (not the phone's); chip-id
        # of the A11 that the iPhone X userland expects.
        ('unique-chip-id', struct.pack('<Q', SWEET_ECID)),
        ('chip-id', u32(0x8015)),
        # Wi-Fi and Bluetooth addresses, as iBoot puts them here. MobileGestalt
        # reads /chosen/mac-address-wifi0 first; without it (and without an
        # arm-io sdio/wlan/marconi-wifi node) every WifiAddress query waits
        # 5 s for an IONetworkController service that never appears.
        # UniqueDeviceID needs WifiAddress, and LaunchServices' first database
        # build asks for UniqueDeviceID once per built-in app (lsd ->
        # InstalledContentLibrary _GenerateBuiltInAppInstallSessionID), which
        # kept SpringBoard at the Apple logo (sargo, 2026-11-28). Synthetic,
        # locally administered addresses, not the phone's.
        ('mac-address-wifi0', bytes([0x02, 0x53, 0x57, 0x45, 0x54, 0x01])),
        ('mac-address-bluetooth0', bytes([0x02, 0x53, 0x57, 0x45, 0x54, 0x02])),
        # Security status as on a dev-fused, undemoted board (tuple 0,0,1,1):
        # MobileGestalt reads these from /chosen, and mobileactivationd's
        # DeviceType then takes its native "Hactivation" branch (state
        # Activated without an activation record; no SEP, no baseband here).
        ('certificate-production-status', u32(0)),
        ('effective-production-status-ap', u32(0)),
        ('certificate-security-mode', u32(1)),
        ('effective-security-mode-sep', u32(1)),
    ], [node('memory-map', [ph()]),
        # Local boot policy (kern_csr.c): SIP relaxed like `csrutil disable`
        # (lp-sip0: untrusted kexts, unrestricted FS, task_for_pid, kernel
        # debugger, dtrace, nvram), lp-sip1: unauthenticated (unsealed) root.
        # The iOS shared cache is in no trust cache, so dyld can only map it
        # with CSR_ALLOW_UNRESTRICTED_FS (vm_unix.c shared region checks).
        node('asmb', [ph(), ('lp-sip0', u64(0x6f)), ('lp-sip1', u32(1))])])

    # SWEET SMP: one homogeneous cluster. Bonito's live FDT has two clusters
    # (cores 0-5 and 6-7); its exact clock rates are intentionally omitted.
    # Start either handset with cpus=1 until XNU PSCI/SMP is board-validated.
    # QEMU retains its original single-CPU tree and MPIDR.
    cpu_nodes = []
    for core in range(1 if qemu else 8):
        cpu_props = [
            ph(),
            ('device_type', cstr('cpu')),
            ('compatible', cstr('arm,armv8') + cstr('qcom,kryo360')) if bonito else
                ('compatible', cstr('qcom,kryo470') + cstr('ARM,v8')),
            ('reg', u32(core << 8)),  # actual MPIDR Aff1:Aff0, NOT logical ID
            ('cpu-id', u32(core)),   # descriptive: XNU assigns IDs by DT order
            ('cluster-id', u32(1 if bonito and core >= 6 else 0)),
            ('cluster-type', u32(0)),  # homogeneous CLUSTER_TYPE_SMP, not AMP
            ('die-cluster-id', u32(0)),
            ('cluster-core-id', u32(core)),
            ('l2-cache-id', u32(core)),  # distinct per-core L2 nodes in live FDT
            ('l3-cache-id', u32(0)),     # shared L3
            ('state', cstr('running' if core == 0 else 'stopped')),
            ('timebase-frequency', u32(timebase)),
        ]
        if not bonito:
            cpu_props.extend([
                ('clock-frequency', u32(2304000000 if core >= 6 else 1804800000)),
                ('bus-frequency', u32(100000000)),
                ('memory-frequency', u32(1866000000)),
                ('peripheral-frequency', u32(timebase)),
                ('fixed-frequency', u32(timebase)),
            ])
        cpu_nodes.append(node(f'cpu{core}', cpu_props))
    cpus = node('cpus', [ph(), ('#address-cells', u32(1)),
                         ('#size-cells', u32(0))], cpu_nodes)

    gic = node('gic', [
        ph(),
        ('compatible', cstr('arm,gic-v3')),
        ('interrupt-controller', b''),
        ('virtual-timer-intid', u32(QEMU_VTIMER_INTID if qemu else VTIMER_INTID)),
        ('reg', u64(gicd - SOC_BASE, GICD_SIZE, gicr - SOC_BASE, GICR_SIZE)),
    ])
    arm_io = node('arm-io', [
        ph(),
        ('device_type', cstr('sweet-io')),
        ('compatible', cstr('sweet-io') + cstr('arm-io')),
        ('#address-cells', u32(2)),
        ('#size-cells', u32(2)),
        ('ranges', u64(0, SOC_BASE, 0x100000000 - SOC_BASE)),
    ], [gic,
        # No hardware: watchdogd checks IODeviceTree:/arm-io/wdt for no-pmu and
        # otherwise crashes trying to set the PMU boot stage (customer builds
        # ignore the -wdt_no_pmu boot-arg).
        node('wdt', [ph(), ('no-pmu', u32(1))]),
        # Main display: IOMobileFramebuffer.framework counts /arm-io children
        # with this device_type and reads the canvas size from the node
        # (the presented iPhone X size, see SweetFramebuffer.cpp);
        # the kernel's AppleCLCD matches the compatible string.
        # The canvas MUST be the size AppleCLCD presents (1125x2436 for every
        # panel that fits inside it), not the panel size: with a 1080x2220
        # canvas on sargo CoreAnimation tried to scale each frame to the
        # display through AppleM2ScalerCSCDriver (CA::WindowServer::IOSurface::
        # copy_iosurface), which does not exist here, and never swapped
        # (boot 2026-11-28: backboardd looping on "IOServiceMatchingfailed
        # for: AppleM2ScalerCSCDriver", no picture).
        node('disp0', [
            ph(),
            ('device_type', cstr('display-subsystem')),
            ('compatible', cstr('sweet,display')),
            ('canvas-width', u32(max(fb_w, 1125))),
            ('canvas-height', u32(max(fb_h, 2436))),
        ])])

    fbcon_props = [
        ph(),
        ('reg', u64(FB, fb_size)),
        ('width', u32(fb_w)),
        ('height', u32(fb_h)),
        ('stride', u32(fb_stride)),
    ]
    if bonito:
        # Always present so shim/loader.c can patch in the bpp/stride it reads
        # from the SDE source pipe (XNU's fbcon accepts 24 or 32).
        fbcon_props.append(('bits-per-pixel', u32(fb_stride // fb_w * 8)))
        # kickoff-reg makes XNU write SDE CTL0 START after drawing. On sargo
        # that breaks the panel stream (one frame, then DSI FIFO underflows):
        # ABL leaves PP0 autorefresh running and the shim keeps it on, so the
        # panel follows the buffer by itself. Bonito is untested either way.
        if not sargo:
            fbcon_props.append(('kickoff-reg', u64(0x0ae0201c)))
    fbcon = node('sweet-fbcon', fbcon_props)

    # bsd/dev/sweet_ufs.c: the UFS host ABL leaves running (absolute physical reg).
    ufs = node('sweet-ufs', [
        ph(),
        ('compatible', cstr('qcom,ufshc')),
        ('reg', u64(UFS, UFS_SIZE)),
    ])

    # pmap_compute_max_asids requires the node even when no overrides are set.
    # An absent pmap-max-asids property selects XNU's own MAX_ASIDS default.
    # No effaceable storage: keybagd then reads /private/var/keybags/systembag.kb
    # as a plain plist instead of decrypting it with the effaceable key.
    defaults = node('defaults', [ph(), ('no-effaceable-storage', u32(1))])

    # MobileGestalt HomeButtonType = IODeviceTree:/buttons home-button-type
    # (D22AP: 2, no Home button; absent = 0 = Home-button device).
    buttons = node('buttons', [
        ph(),
        ('button-names', cstr('volup') + cstr('voldown') + cstr('hold')),
        ('home-button-type', u32(2)),
        ('opposed-power-vol-buttons', u32(1)),
    ])

    product_props = d22ap_product()
    product = [node('product', [ph()] + product_props)] if product_props else []

    # Panic log region. /pram reg = <phys size>; it sits just above the
    # dram-size we expose, so XNU maps it but never allocates into it.
    pram = node('pram', [ph(), ('reg', u64(panic_base) + u64(PANIC_LOG_SIZE))])

    # Keep the iPhone X identity used by the iOS 16 userland while exposing
    # the actual hardware platform to XNU and IOKit.
    compatible = cstr('D22AP') + cstr('iPhone10,3')
    if bonito:
        compatible += cstr('qcom,sdm670') + (cstr('google,sargo') if sargo else b'') + cstr('google,bonito')
    else:
        compatible += cstr('xiaomi,sweet') + cstr('qcom,sm7150')
    compatible += cstr('AppleARM')
    return node('device-tree', [
        ph(),
        ('compatible', compatible),
        ('model', cstr('iPhone10,3')),
        ('target-type', cstr('D22')),
        ('target-sub-type', cstr('D22AP')),
        ('manufacturer', cstr('Apple Inc.')),
        ('#address-cells', u32(2)),
        ('#size-cells', u32(2)),
    ], [chosen, defaults, cpus, arm_io, fbcon, buttons, pram] + product +
       ([] if qemu or bonito else [ufs]))


if __name__ == '__main__':
    if len(sys.argv) < 2:
        raise SystemExit('usage: mkadt.py OUT.adt [--dump] [--qemu] [--highmem] [--bonito | --sargo [--lowmem]]')
    root = build(qemu='--qemu' in sys.argv, highmem='--highmem' in sys.argv,
                 bonito='--bonito' in sys.argv, sargo='--sargo' in sys.argv,
                 bigmem=False if '--lowmem' in sys.argv else True if '--bigmem' in sys.argv else None)
    blob = adt.serialize(root)
    open(sys.argv[1], 'wb').write(blob)
    if '--dump' in sys.argv:
        adt.dump(adt.parse(blob)[0])
    print(f'{sys.argv[1]}: {len(blob)} bytes', file=sys.stderr)
