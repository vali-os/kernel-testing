"""Small DT fixtures for shared-tree and platform publication checks."""
import struct
import sys
from pathlib import Path


def cells(*values):
    return struct.pack('>' + 'I' * len(values), *values)


def string(value):
    return value.encode() + b'\0'


class Tree:
    def __init__(self):
        self.structure = bytearray()
        self.strings = bytearray()

    def begin(self, name):
        self.structure += cells(1) + string(name)
        self.structure += b'\0' * (-len(self.structure) % 4)

    def prop(self, name, value):
        offset = len(self.strings)
        self.strings += string(name)
        self.structure += cells(3, len(value), offset) + value
        self.structure += b'\0' * (-len(self.structure) % 4)

    def end(self):
        self.structure += cells(2)

    def finish(self):
        structure = self.structure + cells(9)
        strings_offset = 56 + len(structure)
        return (cells(0xd00dfeed, strings_offset + len(self.strings), 56,
                      strings_offset, 40, 17, 16, 0, len(self.strings), len(structure))
                + bytes(16) + structure + self.strings)


def controllers(t):
    """GPIO and clock controller cases for DeviceControllerEnable.

    The client nodes use made-up compatibles, because deviced must find
    controllers through the standard "mboxes", "gpio-controller" and
    "#clock-cells" properties only. mailbox@2000 is named by the client node
    "firmware", which has an enabled GPIO expander and clocks. mailbox@2100 is
    named by a second client node whose expander is disabled and which has no
    clocks. mailbox@2200 has two client nodes, each with an enabled child that
    has #clock-cells, and the first one has two GPIO controllers with
    different compatibles. Both kinds are ambiguous until the manifest's
    controller compatibles pick one child. clock@2300 is its
    own clock controller. gpio@3000 is its own GPIO controller. gpio@3100 has
    a malformed #gpio-cells and gpio@3200 uses three cells.

    The route-* nodes are targets for manifest clock routes: one usable node,
    two nodes with the same compatible, one with two clock cells and one that
    is disabled.
    """
    for name, handle in [('mailbox@2000', 200), ('mailbox@2100', 201), ('mailbox@2200', 211)]:
        t.begin(name)
        t.prop('compatible', string('brcm,bcm2835-mbox'))
        t.prop('reg', cells(int(name[-4:], 16), 0x40))
        t.prop('#mbox-cells', cells(0))
        t.prop('phandle', cells(handle))
        t.end()
    t.begin('firmware')
    t.prop('compatible', b'test,mailbox-client\0simple-mfd\0')
    t.prop('mboxes', cells(200))
    t.prop('phandle', cells(202))
    t.begin('gpio')
    t.prop('compatible', string('test,gpio-expander'))
    t.prop('gpio-controller', b'')
    t.prop('#gpio-cells', cells(2))
    t.prop('phandle', cells(203))
    t.end()
    t.begin('clocks')
    t.prop('compatible', string('test,clocks'))
    t.prop('#clock-cells', cells(1))
    t.prop('phandle', cells(204))
    t.end()
    t.end()
    t.begin('firmware-other')
    t.prop('compatible', string('test,mailbox-client'))
    t.prop('mboxes', cells(201))
    t.begin('gpio')
    t.prop('compatible', string('test,gpio-expander'))
    t.prop('gpio-controller', b'')
    t.prop('#gpio-cells', cells(2))
    t.prop('status', string('disabled'))
    t.end()
    t.end()
    for name, clocks in [('client-a', 'test,clocks-a'), ('client-b', 'test,clocks-b')]:
        t.begin(name)
        t.prop('mboxes', cells(211))
        t.begin('clocks')
        t.prop('compatible', string(clocks))
        t.prop('#clock-cells', cells(1))
        t.end()
        if name == 'client-a':
            for child, compatible in [('gpio-a', 'test,gpio-expander'), ('gpio-b', 'test,other-gpio')]:
                t.begin(child)
                t.prop('compatible', string(compatible))
                t.prop('gpio-controller', b'')
                t.prop('#gpio-cells', cells(2))
                t.end()
        t.end()
    t.begin('clock@2300')
    t.prop('compatible', string('test,own-clock'))
    t.prop('reg', cells(0x2300, 0x40))
    t.prop('#clock-cells', cells(1))
    t.prop('phandle', cells(212))
    t.end()
    for name, compatible, clock_cells, status in [('route-a', 'test,route-target', 1, None),
                                                  ('route-b', 'test,route-double', 1, None),
                                                  ('route-c', 'test,route-double', 1, None),
                                                  ('route-d', 'test,route-wide', 2, None),
                                                  ('route-e', 'test,route-disabled', 1, 'disabled')]:
        t.begin(name)
        t.prop('compatible', string(compatible))
        t.prop('#clock-cells', cells(clock_cells))
        if status is not None:
            t.prop('status', string(status))
        t.end()
    for name, handle, gpio_cells in [('gpio@3000', 206, cells(2)),
                                      ('gpio@3100', 207, cells(2, 2)),
                                      ('gpio@3200', 208, cells(3))]:
        t.begin(name)
        t.prop('compatible', string('test,gpio'))
        t.prop('reg', cells(int(name[-4:], 16), 0x40))
        t.prop('gpio-controller', b'')
        t.prop('#gpio-cells', gpio_cells)
        t.prop('phandle', cells(handle))
        t.end()
    t.begin('orphan-reset')
    t.prop('#reset-cells', cells(1))
    t.prop('phandle', cells(210))
    t.end()
    # Waits for firmware clock 7 until mailbox@2000 enables its clock controller.
    t.begin('held@4000')
    t.prop('compatible', string('test,held'))
    t.prop('reg', cells(0x4000, 0x40))
    t.prop('clocks', cells(204, 7))
    t.end()
    # Waits for a reset controller that never gets an owner.
    t.begin('never@4100')
    t.prop('compatible', string('test,never'))
    t.prop('reg', cells(0x4100, 0x40))
    t.prop('resets', cells(210, 1))
    t.end()
    # Names a GPIO line of a controller with three cells, which deviced cannot
    # name, so its plan does not decode.
    t.begin('odd-line@4200')
    t.prop('compatible', string('test,odd-line'))
    t.prop('reg', cells(0x4200, 0x40))
    t.prop('reset-gpios', cells(208, 1, 2, 3))
    t.end()
    # GPIO line references. "lines" has no compatible, so it is not published.
    t.begin('lines')
    t.prop('enable-gpios', cells(203, 4, 1))
    t.prop('gpios', cells(206, 1, 0, 203, 6, 0))
    t.prop('bad-gpios', cells(207, 1, 0))
    t.prop('three-gpios', cells(208, 1, 2, 3))
    t.end()


def supplies(t):
    """Regulators and their consumers for the supply rules.

    All regulator lines sit on gpio@3000 (phandle 206), which a test enables
    as a GPIO controller. Until then every regulator with a line waits.
    reg-switched has the active-low flag in its reference, which
    enable-active-high overrides. reg-low has no enable-active-high, so its
    enable line is active low. reg-select has an active-low selector line.
    reg-vin uses vin-supply and gets no owner, so stuck@5200 waits forever.
    """
    t.begin('reg-switched')
    t.prop('compatible', string('regulator-fixed'))
    t.prop('regulator-name', string('switched'))
    t.prop('regulator-min-microvolt', cells(3300000))
    t.prop('regulator-max-microvolt', cells(3300000))
    t.prop('gpios', cells(206, 10, 1))
    t.prop('enable-active-high', b'')
    t.prop('startup-delay-us', cells(1000))
    t.prop('off-on-delay-us', cells(20000))
    t.prop('phandle', cells(220))
    t.end()
    t.begin('reg-low')
    t.prop('compatible', string('regulator-fixed'))
    t.prop('regulator-min-microvolt', cells(1800000))
    t.prop('regulator-max-microvolt', cells(1800000))
    t.prop('gpio', cells(206, 11, 0))
    t.prop('regulator-boot-on', b'')
    t.prop('phandle', cells(221))
    t.end()
    t.begin('reg-always')
    t.prop('compatible', string('regulator-fixed'))
    t.prop('regulator-min-microvolt', cells(5000000))
    t.prop('regulator-max-microvolt', cells(5000000))
    t.prop('regulator-always-on', b'')
    t.prop('phandle', cells(222))
    t.end()
    t.begin('reg-select')
    t.prop('compatible', string('regulator-gpio'))
    t.prop('regulator-min-microvolt', cells(1800000))
    t.prop('regulator-max-microvolt', cells(3300000))
    t.prop('regulator-settling-time-us', cells(5000))
    t.prop('startup-delay-us', cells(2000))
    t.prop('gpios', cells(206, 12, 1))
    t.prop('states', cells(1800000, 1, 3300000, 0))
    t.prop('enable-gpios', cells(206, 13, 0))
    t.prop('enable-active-high', b'')
    t.prop('phandle', cells(223))
    t.end()
    t.begin('reg-vin')
    t.prop('compatible', string('regulator-fixed'))
    t.prop('vin-supply', cells(222))
    t.prop('phandle', cells(224))
    t.end()
    t.begin('powered@5000')
    t.prop('compatible', string('test,powered'))
    t.prop('reg', cells(0x5000, 0x40))
    t.prop('vdd-supply', cells(220))
    t.prop('vio-supply', cells(223))
    t.prop('vaux-supply', cells(222))
    t.prop('vlow-supply', cells(221))
    t.prop('clocks', cells(204, 9, 10))
    t.end()
    t.begin('shared@5100')
    t.prop('compatible', string('test,shared'))
    t.prop('reg', cells(0x5100, 0x40))
    t.prop('vdd-supply', cells(220))
    t.end()
    t.begin('stuck@5200')
    t.prop('compatible', string('test,stuck'))
    t.prop('reg', cells(0x5200, 0x40))
    t.prop('vdd-supply', cells(224))
    t.end()


def firmware_nodes(t):
    """Nodes for the firmware node request (OSIOCTLREQUEST_FIRMWARE_NODE).

    described@6000 has a property larger than one request chunk, a flag, a
    number, a string list and three children: one with "reg", one disabled
    with "reg", and one without "reg". huge@6100 has a description larger
    than DEVICE_FIRMWARE_NODE_MAX_LENGTH.
    """
    t.begin('described@6000')
    t.prop('compatible', string('test,described'))
    t.prop('reg', cells(0x6000, 0x40))
    t.prop('big', bytes((i * 7) & 0xff for i in range(3000)))
    t.prop('flag', b'')
    t.prop('number', cells(7))
    t.prop('names', b'one\0two\0')
    for name, reg, status in [('fn@1', 1, None), ('fn@2', 2, 'disabled'), ('plain', None, None)]:
        t.begin(name)
        if reg is not None:
            t.prop('reg', cells(reg, 4))
        if status is not None:
            t.prop('status', string(status))
        t.end()
    t.end()
    t.begin('huge@6100')
    t.prop('compatible', string('test,huge'))
    t.prop('reg', cells(0x6100, 0x40))
    t.prop('blob', bytes(33000))
    t.end()
    firmware_subtrees(t)


def firmware_subtrees(t):
    """Nodes for descriptions with the nodes below the device (depth 1 to 3).

    mac-direct@6200 is shaped like the RP1 Ethernet MAC of the Raspberry Pi 5:
    its PHY is a direct child, named by phy-handle, and a second PHY is
    disabled. mac-mdio@6300 is shaped like the GENET of the Raspberry Pi 4:
    its PHY sits below an MDIO child, and the PHY has two levels of nodes
    below it, so depth 3 stops one level short of the last. A disabled child
    has a child of its own. wide@6400 fits the limit alone but not with its
    children. bad-cells@6500 has a child whose "#address-cells" is not one
    cell. Both children of twins@6600 hold the same phandle.
    """
    t.begin('mac-direct@6200')
    t.prop('compatible', string('test,mac-direct'))
    t.prop('reg', cells(0x6200, 0x40))
    t.prop('#address-cells', cells(1))
    t.prop('#size-cells', cells(0))
    t.prop('phy-mode', string('rgmii-id'))
    t.prop('phy-handle', cells(240))
    t.prop('local-mac-address', bytes([2, 0, 0, 0, 0, 1]))
    t.begin('ethernet-phy@1')
    t.prop('reg', cells(1))
    t.prop('max-speed', cells(100))
    t.prop('phandle', cells(240))
    t.end()
    t.begin('ethernet-phy@3')
    t.prop('reg', cells(3))
    t.prop('status', string('disabled'))
    t.end()
    t.end()
    t.begin('mac-mdio@6300')
    t.prop('compatible', string('test,mac-mdio'))
    t.prop('reg', cells(0x6300, 0x80))
    t.prop('#address-cells', cells(1))
    t.prop('#size-cells', cells(1))
    t.prop('phy-mode', string('rgmii-rxid'))
    t.prop('phy-handle', cells(241))
    t.begin('mdio@14')
    t.prop('compatible', string('test,mdio'))
    t.prop('reg', cells(0x14, 0x8))
    t.prop('#address-cells', cells(1))
    t.prop('#size-cells', cells(0))
    t.begin('ethernet-phy@1')
    t.prop('reg', cells(1))
    t.prop('linux,phandle', cells(241))
    t.begin('leds')
    t.prop('#address-cells', cells(1))
    t.prop('#size-cells', cells(0))
    t.begin('led@0')
    t.prop('reg', cells(0))
    t.end()
    t.end()
    t.end()
    t.end()
    t.begin('off')
    t.prop('status', string('disabled'))
    t.begin('inner')
    t.prop('status', string('okay'))
    t.end()
    t.end()
    t.end()
    t.begin('wide@6400')
    t.prop('compatible', string('test,wide'))
    t.prop('reg', cells(0x6400, 0x40))
    for i in range(3):
        t.begin(f'part@{i}')
        t.prop('reg', cells(i, 4))
        t.prop('blob', bytes(12000))
        t.end()
    t.end()
    t.begin('bad-cells@6500')
    t.prop('compatible', string('test,bad-cells'))
    t.prop('reg', cells(0x6500, 0x40))
    t.begin('broken')
    t.prop('#address-cells', bytes(3))
    t.end()
    t.end()
    t.begin('twins@6600')
    t.prop('compatible', string('test,twins'))
    t.prop('reg', cells(0x6600, 0x40))
    for name in ['a', 'b']:
        t.begin(name)
        t.prop('phandle', cells(242))
        t.end()
    t.end()
    gpio_lines(t)


def gpio_lines(t):
    """Nodes for the GPIO lines that a driver sets itself.

    gpio@6700 is a GPIO controller (phandle 243). It names a line of its own
    and has a hog, so its own plan has no line. lined@6800 names lines of it
    on its own node (one active high, one active low, one that the regulator
    reg-line drives), on its child phy@1 and three levels down on c. The line
    of the disabled child off, the line of d four levels down and the line of
    its own controller sub@0 are no lines of its plan.
    """
    t.begin('gpio@6700')
    t.prop('compatible', string('test,line-gpio'))
    t.prop('reg', cells(0x6700, 0x40))
    t.prop('gpio-controller', b'')
    t.prop('#gpio-cells', cells(2))
    t.prop('ready-gpios', cells(243, 9, 0))
    t.prop('phandle', cells(243))
    t.begin('hog')
    t.prop('gpio-hog', b'')
    t.prop('gpios', cells(4, 0))
    t.prop('output-high', b'')
    t.end()
    t.end()
    t.begin('reg-line')
    t.prop('compatible', string('regulator-fixed'))
    t.prop('regulator-name', string('line'))
    t.prop('gpios', cells(243, 10, 0))
    t.prop('enable-active-high', b'')
    t.prop('phandle', cells(245))
    t.end()
    t.begin('lined@6800')
    t.prop('compatible', string('test,lined'))
    t.prop('reg', cells(0x6800, 0x40))
    t.prop('#address-cells', cells(1))
    t.prop('#size-cells', cells(0))
    t.prop('reset-gpios', cells(243, 1, 0))
    t.prop('enable-gpios', cells(243, 2, 1))
    t.prop('power-gpios', cells(243, 10, 0))
    t.prop('relay-gpios', cells(244, 0, 0))
    t.begin('phy@1')
    t.prop('reg', cells(1))
    t.prop('reset-gpios', cells(243, 3, 1))
    t.end()
    t.begin('off')
    t.prop('status', string('disabled'))
    t.prop('reset-gpios', cells(243, 5, 0))
    t.end()
    t.begin('sub@0')
    t.prop('reg', cells(0))
    t.prop('gpio-controller', b'')
    t.prop('#gpio-cells', cells(2))
    t.prop('phandle', cells(244))
    t.end()
    t.begin('a')
    t.begin('b')
    t.begin('c')
    t.prop('y-gpios', cells(243, 7, 0))
    t.begin('d')
    t.prop('x-gpios', cells(243, 6, 0))
    t.end()
    t.end()
    t.end()
    t.end()
    t.end()


def fixture(console, bad_devices=False, bad_bus=False):
    """The synthetic tree. bad_devices gives device@120 a register range of
    zero bytes with a device below it, and adds a device whose interrupt names
    no controller. bad_bus gives the soc bus an #address-cells of two cells.
    """
    t = Tree()
    t.begin('')
    t.prop('#address-cells', cells(2))
    t.prop('#size-cells', cells(2))
    t.begin('memory@0')
    t.prop('device_type', string('memory'))
    t.prop('reg', cells(0, 0, 0, 0x10000000))
    t.end()
    t.begin('chosen')
    t.prop('stdout-path', string(console))
    t.end()
    t.begin('aliases')
    t.prop('serial0', string('/soc/serial@1000'))
    t.end()
    t.begin('gic')
    t.prop('compatible', string('arm,gic-400'))
    t.prop('phandle', cells(1))
    t.prop('#interrupt-cells', cells(3))
    t.prop('interrupt-controller', b'')
    t.end()
    t.begin('soc')
    t.prop('compatible', string('simple-bus'))
    t.prop('#address-cells', cells(1, 1) if bad_bus else cells(1))
    t.prop('#size-cells', cells(1))
    t.prop('ranges', cells(0, 1, 0, 0x10000))
    t.prop('dma-ranges', cells(0x40000000, 0, 0, 0x10000000))
    t.prop('interrupt-parent', cells(1))
    t.begin('device@120')
    t.prop('compatible', b'test,device\0test,generic\0')
    t.prop('reg', cells(0x120, 0x20, 0x200, 0 if bad_devices else 0x40))
    t.prop('interrupts', cells(0, 40, 4, 0, 41, 1))
    t.prop('clocks', cells(10))
    if bad_devices:
        t.begin('below-bad')
        t.prop('compatible', string('test,below-bad'))
        t.end()
    t.end()
    if bad_devices:
        t.begin('lost-irq@400')
        t.prop('compatible', string('test,lost-irq'))
        t.prop('reg', cells(0x400, 0x40))
        t.prop('interrupts-extended', cells(999, 0, 44, 4))
        t.end()
    t.begin('serial@1000')
    t.prop('compatible', string('arm,pl011'))
    t.prop('reg', cells(0x1000, 0x100))
    t.end()
    # Broadcom L2 interrupt controllers (level and edge variants) and devices
    # referencing them, both alone and mixed with the GIC.
    t.begin('l2-intc')
    t.prop('compatible', string('brcm,bcm7271-l2-intc'))
    t.prop('phandle', cells(103))
    t.prop('#interrupt-cells', cells(1))
    t.prop('interrupt-controller', b'')
    t.end()
    t.begin('l2-edge-intc')
    t.prop('compatible', string('brcm,l2-intc'))
    t.prop('phandle', cells(104))
    t.prop('#interrupt-cells', cells(1))
    t.prop('interrupt-controller', b'')
    t.end()
    t.begin('l2-no-controller')
    t.prop('compatible', string('brcm,bcm7271-l2-intc'))
    t.prop('phandle', cells(105))
    t.prop('#interrupt-cells', cells(1))
    t.end()
    t.begin('l2-two-cells')
    t.prop('compatible', string('brcm,bcm7271-l2-intc'))
    t.prop('phandle', cells(106))
    t.prop('#interrupt-cells', cells(2))
    t.prop('interrupt-controller', b'')
    t.end()
    t.begin('l2-device@180')
    t.prop('compatible', string('test,l2-device'))
    t.prop('reg', cells(0x180, 0x40))
    t.prop('interrupt-parent', cells(103))
    t.prop('interrupts', cells(5))
    t.end()
    t.begin('mixed-irq@1c0')
    t.prop('compatible', string('test,mixed-irq'))
    t.prop('reg', cells(0x1c0, 0x40))
    t.prop('interrupts-extended', cells(104, 7, 1, 0, 40, 4))
    t.end()
    # Interrupt nexus nodes have both interrupt-parent and #interrupt-cells,
    # like pcie2 on the Pi 5. Their own interrupts go to the GIC, and their
    # children's interrupts go to the nexus. The second nexus has no phandle,
    # so its child must end up with no interrupt parent.
    for name, phandle in [('irq-nexus', 102), ('irq-nexus-unnamed', None)]:
        t.begin(name)
        if phandle is not None:
            t.prop('phandle', cells(phandle))
        t.prop('interrupt-parent', cells(1))
        t.prop('#interrupt-cells', cells(1))
        t.prop('interrupts', cells(0, 42, 4))
        t.begin('irq-child')
        t.prop('interrupts', cells(3))
        t.end()
        t.end()
    # Exercise entry-array growth, provider indexing and sibling ancestry.
    for i in range(70):
        t.begin(f'provider{i}')
        t.prop('phandle', cells(i + 10))
        t.prop('#clock-cells', cells(0))
        if i == 0:
            t.prop('compatible', string('fixed-clock'))
            t.prop('clock-frequency', cells(24000000))
        t.end()
    t.begin('dependency-owner')
    t.prop('compatible', string('test,dependency-owner'))
    t.prop('phandle', cells(100))
    for prop in ['#clock-cells', '#reset-cells', '#power-domain-cells', '#phy-cells']:
        t.prop(prop, cells(1))
    t.begin('default-pins')
    t.prop('phandle', cells(101))
    t.end()
    t.end()
    t.begin('dependent')
    t.prop('compatible', string('test,dependent'))
    t.prop('power-domains', cells(100, 11))
    t.prop('vdd-supply', cells(100))
    t.prop('clocks', cells(100, 22))
    t.prop('resets', cells(100, 33))
    t.prop('pinctrl-names', string('default'))
    t.prop('pinctrl-0', cells(101))
    t.prop('phys', cells(100, 44))
    t.end()
    # Device reset (OSIOCTLREQUEST_DEVICE_RESET): an owner of power domains,
    # clocks and resets, and a bus that names a reset of its own. reset-device
    # holds a power domain, a clock and three resets of its own node, and has
    # an interrupt line. reset-sibling names only a clock, so its one reset
    # comes from the bus and is not its own.
    t.begin('reset-owner')
    t.prop('compatible', string('test,reset-owner'))
    t.prop('phandle', cells(150))
    for prop in ['#clock-cells', '#reset-cells', '#power-domain-cells']:
        t.prop(prop, cells(1))
    t.end()
    t.begin('reset-bus')
    t.prop('compatible', string('simple-bus'))
    t.prop('#address-cells', cells(1))
    t.prop('#size-cells', cells(1))
    t.prop('ranges', b'')
    t.prop('dma-ranges', b'')
    t.prop('interrupt-parent', cells(1))
    t.prop('resets', cells(150, 9))
    t.begin('reset-device')
    t.prop('compatible', string('test,reset-device'))
    t.prop('power-domains', cells(150, 1))
    t.prop('clocks', cells(150, 2))
    t.prop('resets', cells(150, 3, 150, 4, 150, 5))
    t.prop('interrupts', cells(0, 43, 4))
    t.end()
    # Interrupt controllers that are disabled: one by its own status, one
    # because the node above it is disabled. A device that names one of them
    # is left out of the bus, and every other device stays.
    t.begin('l2-off')
    t.prop('compatible', string('brcm,bcm2711-l2-intc'))
    t.prop('phandle', cells(107))
    t.prop('#interrupt-cells', cells(1))
    t.prop('interrupt-controller', b'')
    t.prop('status', string('disabled'))
    t.end()
    t.begin('off-block')
    t.prop('compatible', string('test,off-block'))
    t.prop('status', string('disabled'))
    t.begin('l2-below-off')
    t.prop('compatible', string('brcm,bcm2711-l2-intc'))
    t.prop('phandle', cells(108))
    t.prop('#interrupt-cells', cells(1))
    t.prop('interrupt-controller', b'')
    t.end()
    t.end()
    t.begin('irq-off@300')
    t.prop('compatible', string('test,irq-off'))
    t.prop('reg', cells(0x300, 0x40))
    t.prop('interrupt-parent', cells(107))
    t.prop('interrupts', cells(2))
    t.end()
    t.begin('irq-below-off@340')
    t.prop('compatible', string('test,irq-below-off'))
    t.prop('reg', cells(0x340, 0x40))
    t.prop('interrupts-extended', cells(108, 2))
    t.end()
    t.begin('reset-sibling')
    t.prop('compatible', string('test,reset-sibling'))
    t.prop('clocks', cells(150, 2))
    t.end()
    t.end()
    controllers(t)
    supplies(t)
    firmware_nodes(t)
    for name, compatible, status in [('disabled', 'simple-bus', 'disabled'),
                                      ('pcie', 'brcm,bcm2712-pcie', 'okay'),
                                      ('i2c', 'test,i2c', 'okay')]:
        t.begin(name)
        t.prop('compatible', string(compatible))
        t.prop('status', string(status))
        t.begin('excluded')
        t.prop('compatible', string('test,excluded'))
        t.end()
        t.end()
    # An unrepresentable bus must also exclude its descendants.
    t.begin('oversized')
    t.prop('compatible', b'simple-bus\0' + b'x' * 520 + b'\0')
    t.begin('excluded')
    t.prop('compatible', string('test,excluded'))
    t.end()
    t.end()
    t.end()
    t.end()
    return t.finish()


if __name__ == '__main__':
    output = Path(sys.argv[1])
    output.mkdir(parents=True, exist_ok=True)
    for name, console in [('alias', 'serial0:115200n8'),
                          ('absolute', '/soc/serial@1000:115200'),
                          ('missing-alias', 'missing:115200')]:
        (output / f'{name}.dtb').write_bytes(fixture(console))
    (output / 'bad-devices.dtb').write_bytes(fixture('serial0', bad_devices=True))
    (output / 'bad-bus.dtb').write_bytes(fixture('serial0', bad_bus=True))
    (output / 'bad-tail.dtb').write_bytes(fixture('serial0')[:-1])
